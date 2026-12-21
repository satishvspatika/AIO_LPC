#include "sim7600_driver.h"
#include "hal_power.h"
#include "storage_log.h"
#include "user_config.h"
#include "flash_nvram.h"
#include "flash_log.h"
#include "intermcu_protocol.h"
#include "sms_cmd.h"
#include "fw_app.h"
#include "ui_display.h"
#include "telemetry_formatter.h"
#include "lpc17xx_uart.h"
#include "lpc17xx_pinsel.h"
#include "lpc17xx_gpio.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "net_policy.h"
#include "ota.h"
#include "text_scan.h"

#define NET_VOICE_ONLY_WAIT_SEC 8   /* CREG registered: this long for data registration before going on */

static net_policy_t s_net;      /* Radio mode learning, kept in RATMODE.DAT between power-ons */
static int s_net_mode = 0;      /* Mode this power-on registered on: NET_4G, NET_2G or 0 */
static long s_clock_drift = 0;  /* v6.9.60: seconds from the server at its last time check (health report) */

int sim7600_slot_network(void)
{
    return s_net_mode;  /* NET_4G is 4, NET_2G is 2 */
}

long sim7600_last_clock_drift(void)
{
    return s_clock_drift;
}

static void save_net_policy(void)
{
    char text[NET_POLICY_TEXT_LEN + 8];
    net_policy_format(&s_net, text, sizeof(text));
    storage_state_save(RAT_MODE_FILENAME, text);
}

/* v6.9.55 (build 8): AT+CNMP answered ERROR once (001903, 14 Nov 15:01:04, both CNMP=38 and
 * CNMP=13): the modem stayed in automatic mode, the slot went out on 3G, and that taught "2G first".
 * Tried 3 times; if the mode still isn't taken, this slot teaches the radio-mode learning nothing. */
static bool s_rat_unsure = false;
/* Build 20: automatic mode (AT+CNMP=2) was set this power-on: see sim7600_power_off() */
static bool s_radio_mode_auto = false;
/* Build 20: the last SMS check took a command for this unit (not just any SMS) */
static bool s_last_check_command = false;

static void send_raw(const char *cmd);
static void clear_rx(void);
static bool wait_response(const char *expected, uint32_t timeout_ms, char *out_capture, size_t cap_size);
static bool ask(const char *cmd, const char *expected, uint32_t timeout_ms);
static bool set_pdp_contexts(const char *apn);

static bool set_rat_mode(const char *rat_cmd)
{
    for (int t = 0; t < 3; t++) {
        if (t) {
            vTaskDelay(1000 / portTICK_RATE_MS);
        }
        if (ask(rat_cmd, "OK", 1000)) {
            return true;
        }
    }
    s_rat_unsure = true;
    storage_log_debug("MODEM", "CNMP refused 3 times: radio mode not learned this slot");
    return false;
}

static void saved_apn_note_delivery(void);

static uint32_t sim_tag(void);

void sim7600_note_slot_delivery(bool delivered, bool network_fault)
{
    if (delivered) {
        saved_apn_note_delivery();
    }
    if (s_net_mode == 0 || s_rat_unsure) {
        return;
    }
    /* 7.07: with no card the learning below is lost at power-off, and every slot tried 4G first (1961, 19 Dec
     * 2026: 4G registers but refuses data every second slot). So this one thing is kept in flash. A full 4G
     * check twice a day takes it back: two writes a day at most in normal service. */
    if (!storage_sd_is_ok() && s_net_mode == NET_4G && (delivered || network_fault)) {
        flash_nvram_set_use_2g(!delivered, sim_tag());
    }
    net_policy_t before = s_net;
    net_policy_delivery(&s_net, s_net_mode, delivered, network_fault);
    if (memcmp(&before, &s_net, sizeof(s_net)) != 0) {
        save_net_policy();
        if (before.primary != s_net.primary) {
            /* v6.9.55: was always "4G registers but can't send", also when 4G simply wasn't found and
             * the slot went out on 2G (001903, 14 Nov 08:45) */
            storage_log_debug("MODEM", s_net.primary == NET_4G ? "Back to 4G first"
                                       : (s_net.datafail4 >= NET_SKIP_4G_AFTER_FAIL ? "4G registers but can't send here: 2G first from now"
                                                                                    : "Sent on 2G (no 4G this time): 2G first from now"));
        }
    }
}

#define UART_MODEM      LPC_UART2
#define PIN_SIM_SEL     0       /* P0.0: SIM select (Output LOW = Holder J1A) */
#define PIN_PWR_KEY     1       /* P0.1: SIM7600 PWRKEY (Active LOW pulse, resting HIGH) */

/* v6.9.55 (build 12): the modem boots by itself when its 3.8V rail comes on and answers AT about
 * 16-18 s later (bench, 2026-11-08). The CTRL switches that rail on with the LPC1768's; since CTRL
 * v1.15 that is 40 s after the slot boundary, so at +62 s the modem can still be booting. A PWRKEY
 * pulse is for a modem that is off with its rail on: it is only given once the rail has been on this
 * long and the modem still doesn't answer. */
#define MODEM_BOOT_WAIT_SEC 30
static portTickType s_rail_on_tick = 0;     /* When the rail last came on (boot: the CTRL's wake) */
static bool s_rail_cut = false;             /* Cut by sim7600_power_off since */
static char s_rail_msg[64];                 /* Static: Modem task stack (sim7600_power_on runs under the modem lock) */

static void modem_rail_on(void)
{
    hal_power_modem_on();
    if (s_rail_cut) {
        s_rail_cut = false;
        s_rail_on_tick = xTaskGetTickCount();
    }
}

static uint32_t modem_rail_age_sec(void)
{
    return (uint32_t)((xTaskGetTickCount() - s_rail_on_tick) / configTICK_RATE_HZ);
}

#define RX_BUFFER_SIZE  2048
static char s_rx_buf[RX_BUFFER_SIZE];
static volatile uint16_t s_rx_head = 0;
static volatile uint16_t s_rx_tail = 0;

/* Static buffers to prevent task stack overflows in FreeRTOS */
static char s_rx_temp[RX_BUFFER_SIZE];
static char s_http_req[1024];
static char s_http_capture[1024];
static const char *s_active_apn = "";
static const char *s_pdp_set_apn = NULL;    /* APN the contexts were set for at this modem power-on */
static bool s_bearer_ready = false; /* AT+CGACT done since the modem last started or changed APN */
/* 7.07: both in AHB SRAM (after the FreeRTOS heap, which stays at 0x2007C000), for main RAM. Start-up does not clear that: list_sms() fills them before any use */
static char s_sms_capture[1024] __attribute__((section(".bss.$RamAHB32")));   /* An SMS list: about 8 messages (v6.9.41; 512 held 4) */
static char s_sms_capture2[1024] __attribute__((section(".bss.$RamAHB32")));  /* The list taken again while more arrive (v6.9.55) */
static sms_seen_t s_seen;          /* Messages already handled (v6.9.55), SMS_SEEN_FILENAME */
static bool s_seen_loaded = false;

static int count_listed(const char *list)
{
    int n = 0;
    for (const char *p = strstr(list, "+CMGL: "); p; p = strstr(p + 7, "+CMGL: ")) {
        n++;
    }
    return n;
}

static modem_status_t s_modem_status = {
    .csq_val = 99,
    .csq_dbm = -113,
    .ip_addr = "0.0.0.0",
    .iccid = "",
    .carrier = "SEARCHING",
    .is_registered = false,
    .is_pdp_active = false
};

static volatile bool s_modem_busy = false;

bool sim7600_acquire(uint32_t timeout_ms)
{
    uint32_t elapsed = 0;
    while (s_modem_busy && elapsed < timeout_ms) {
        vTaskDelay((50 + portTICK_RATE_MS - 1) / portTICK_RATE_MS);
        elapsed += 50;
    }
    /* Tested and taken in one step: two tasks must never both get the modem (review, v6.9.51) */
    bool got = false;
    taskENTER_CRITICAL();
    if (!s_modem_busy) {
        s_modem_busy = true;
        got = true;
    }
    taskEXIT_CRITICAL();
    return got;
}

void sim7600_release(void)
{
    s_modem_busy = false;
}

bool sim7600_is_busy(void)
{
    return s_modem_busy;
}

static void delay_ms(uint32_t ms)
{
    vTaskDelay((ms + portTICK_RATE_MS - 1) / portTICK_RATE_MS);
}

static sim7600_progress_cb_t s_progress_cb = NULL;
static volatile bool s_cancel_requested = false;

void sim7600_set_progress_callback(sim7600_progress_cb_t cb)
{
    s_progress_cb = cb;
}

void sim7600_request_cancel(void)
{
    s_cancel_requested = true;
}

void sim7600_clear_cancel(void)
{
    s_cancel_requested = false;
}

bool sim7600_is_cancel_requested(void)
{
    return s_cancel_requested;
}

static void report_progress(const char *msg)
{
    if (msg) {
        storage_log_debug("STEP", msg);
    }
    if (s_progress_cb && msg) {
        s_progress_cb(msg);
    }
}

void UART2_IRQHandler(void)
{
    uint32_t int_id = (UART_MODEM->IIR & UART_IIR_INTID_MASK);
    if (int_id == UART_IIR_INTID_RDA || int_id == UART_IIR_INTID_CTI) {
        while (LPC_UART2->LSR & UART_LSR_RDR) {
            uint8_t c = (uint8_t)LPC_UART2->RBR;
            uint16_t next = (s_rx_head + 1) % RX_BUFFER_SIZE;
            if (next != s_rx_tail) {
                s_rx_buf[s_rx_head] = (char)c;
                s_rx_head = next;
            }
        }
    }
}

void sim7600_init(void)
{
    PINSEL_CFG_Type pin_cfg;

    /* P0.10: TXD2, P0.11: RXD2 */
    pin_cfg.Portnum = 0;
    pin_cfg.Funcnum = 1;
    pin_cfg.Pinmode = 0;
    pin_cfg.OpenDrain = 0;
    pin_cfg.Pinnum = 10;
    PINSEL_ConfigPin(&pin_cfg);
    pin_cfg.Pinnum = 11;
    PINSEL_ConfigPin(&pin_cfg);

    /* P0.0: SIM_SEL (GPIO output driven LOW = SIM holder J1A) */
    pin_cfg.Funcnum = 0;
    pin_cfg.Pinmode = PINSEL_PINMODE_PULLUP;
    pin_cfg.Pinnum = PIN_SIM_SEL;
    PINSEL_ConfigPin(&pin_cfg);
    LPC_GPIO0->FIOCLR = (1UL << PIN_SIM_SEL);   /* LOW = Holder J1A */
    LPC_GPIO0->FIODIR |= (1UL << PIN_SIM_SEL);  /* Output */

    /* P0.1: SIM7600 PWRKEY (GPIO output resting HIGH, active LOW pulse) */
    pin_cfg.Pinnum = PIN_PWR_KEY;
    PINSEL_ConfigPin(&pin_cfg);
    LPC_GPIO0->FIOSET = (1UL << PIN_PWR_KEY); /* Default resting HIGH */
    LPC_GPIO0->FIODIR |= (1UL << PIN_PWR_KEY);/* Output */

    /* Immediately request LPC845 sentry to activate 3.8V switching regulator on boot. On a slot or
     * DSP wake the CTRL has just switched it on with the LPC1768's rail: its age counts from here. */
    hal_power_modem_on();
    s_rail_on_tick = xTaskGetTickCount();
    s_rail_cut = false;

    UART_CFG_Type uart_cfg;
    UART_ConfigStructInit(&uart_cfg);
    uart_cfg.Baud_rate = 115200;
    UART_Init(UART_MODEM, &uart_cfg);

    UART_FIFO_CFG_Type fifo_cfg;
    UART_FIFOConfigStructInit(&fifo_cfg);
    UART_FIFOConfig(UART_MODEM, &fifo_cfg);

    UART_IntConfig(UART_MODEM, UART_INTCFG_RBR, ENABLE);
    NVIC_SetPriority(UART2_IRQn, 6); /* GPRS_V2_UART2_IRQ_PRIO >= configMAX_SYSCALL */
    NVIC_EnableIRQ(UART2_IRQn);
    UART_TxCmd(UART_MODEM, ENABLE);
}

/* Routine commands whose replies tell nothing (an empty SMS list every few seconds, closing a socket
 * that is already closed) are kept out of the log, so it shows what matters */
static bool s_log_quiet = false;
/* Build 14 (review): set while an SMS list (AT+CMGL) is read. The list carries message text, so only
 * a line that is the modem's own error ends the wait: "ERROR" inside a message used to end it, the
 * list was never read, and that message stayed on the SIM and blocked every command after it. */
static bool s_list_wait = false;

static void __attribute__((noinline)) send_raw(const char *cmd)
{
    if (!s_log_quiet) {
        storage_log_debug("MODEM_TX", cmd);
    }
    UART_Send(UART_MODEM, (uint8_t *)cmd, strlen(cmd), BLOCKING);
}

/* v6.9.55: when an incoming SMS last showed up (+CMTI, or one listed). An SMS centre needs the
 * modem's acknowledgement; one that arrived while the unit sent its own SMS or left the network
 * was taken as not delivered and sent again up to an hour later, holding up everything behind it
 * (Airtel, 001903, 14 Nov). Replies and power-off wait a few seconds after an arrival. */
static portTickType s_sms_in_tick = 0;
static bool s_sms_in_seen = false;

static void note_sms_arrival(void)
{
    s_sms_in_tick = xTaskGetTickCount();
    s_sms_in_seen = true;
}

static bool sms_arrived_within(uint32_t ms)
{
    return s_sms_in_seen && (xTaskGetTickCount() - s_sms_in_tick) < (ms / portTICK_RATE_MS);
}

static void clear_rx(void);

/* Until no SMS has arrived for quiet_ms, at most max_ms. Reads (and drops) what the modem sends
 * meanwhile, so a +CMTI arriving during the wait is seen (review, build 9: it only slept before,
 * and an arrival during the wait went unnoticed until after the decision). Returns true if quiet. */
static bool wait_sms_quiet(uint32_t quiet_ms, uint32_t max_ms)
{
    uint32_t waited = 0;
    clear_rx();
    while (sms_arrived_within(quiet_ms)) {
        if (waited >= max_ms) {
            return false;
        }
        vTaskDelay(250 / portTICK_RATE_MS);
        waited += 250;
        clear_rx();
    }
    return true;
}

/* +CMTI in what is about to be thrown away. The match state is kept between calls, so a +CMTI
 * split across two reads is still seen (review, build 9). */
static uint8_t s_cmti_match = 0;
static void scan_ring_for_cmti(void)
{
    static const char pat[] = "+CMTI";
    uint16_t t = s_rx_tail;
    const uint16_t h = s_rx_head;
    while (t != h) {
        char c = s_rx_buf[t];
        s_cmti_match = (c == pat[s_cmti_match]) ? (uint8_t)(s_cmti_match + 1) : (uint8_t)(c == pat[0] ? 1 : 0);
        if (s_cmti_match == sizeof(pat) - 1) {
            note_sms_arrival();
            s_cmti_match = 0;
        }
        t = (uint16_t)((t + 1) % RX_BUFFER_SIZE);
    }
}

static void clear_rx(void)
{
    scan_ring_for_cmti();
    NVIC_DisableIRQ(UART2_IRQn);
    s_rx_head = 0;
    s_rx_tail = 0;
    NVIC_EnableIRQ(UART2_IRQn);
}

/* A match can land mid-reply ("+NETOPEN:" before its ": 1"). Wait for the modem to stop sending,
 * then take everything, so nothing acts on half a line. */
static void rx_settle_and_snapshot(void)
{
    uint16_t last = s_rx_head;
    for (int i = 0; i < 15; i++) {
        delay_ms(20);
        if (s_rx_head == last) {
            break;
        }
        last = s_rx_head;
    }

    uint16_t tail = s_rx_tail;
    uint16_t head = s_rx_head;
    uint16_t idx = 0;
    while (tail != head && idx < sizeof(s_rx_temp) - 1) {
        s_rx_temp[idx++] = s_rx_buf[tail];
        tail = (tail + 1) % RX_BUFFER_SIZE;
    }
    s_rx_temp[idx] = '\0';
}

static bool wait_response(const char *expected, uint32_t timeout_ms, char *out_capture, size_t capture_size)
{
    uint32_t elapsed = 0;
    while (elapsed < timeout_ms) {
        if (s_rx_tail != s_rx_head) {
            /* Snapshot current buffer content using static buffer (prevents stack overflow) */
            uint16_t tail = s_rx_tail;
            uint16_t head = s_rx_head;
            uint16_t idx = 0;

            while (tail != head && idx < sizeof(s_rx_temp) - 1) {
                s_rx_temp[idx++] = s_rx_buf[tail];
                tail = (tail + 1) % RX_BUFFER_SIZE;
            }
            s_rx_temp[idx] = '\0';
            if (strstr(s_rx_temp, "+CMTI")) {
                note_sms_arrival();
            }

            char *match = strstr(s_rx_temp, expected);
            if (match != NULL) {
                rx_settle_and_snapshot();
                head = s_rx_head;
                if (out_capture && capture_size > 0) {
                    strncpy(out_capture, s_rx_temp, capture_size - 1);
                    out_capture[capture_size - 1] = '\0';
                }
                if (!s_log_quiet) {
                    storage_log_debug("MODEM_RX", s_rx_temp);
                }
                s_rx_tail = head;
                return true;
            }

            /* Detect error response to avoid useless long timeouts */
            const bool err = s_list_wait ? (strstr(s_rx_temp, "\r\nERROR\r\n") != NULL ||
                                            strstr(s_rx_temp, "\r\n+CMS ERROR") != NULL ||
                                            strstr(s_rx_temp, "\r\n+CME ERROR") != NULL)
                                         : (strstr(s_rx_temp, "ERROR") != NULL);
            if (err && strstr(expected, "ERROR") == NULL) {
                rx_settle_and_snapshot();
                head = s_rx_head;
                if (out_capture && capture_size > 0) {
                    strncpy(out_capture, s_rx_temp, capture_size - 1);
                    out_capture[capture_size - 1] = '\0';
                }
                if (!s_log_quiet) {
                    storage_log_debug("MODEM_ERR", s_rx_temp);
                }
                s_rx_tail = head;
                return false;
            }
        }
        delay_ms(10);
        elapsed += 10;
    }

    /* Silence is the fault worth seeing: record what was awaited and anything partial */
    char timeout_msg[112];
    uint16_t tail = s_rx_tail, head = s_rx_head, idx = 0;
    while (tail != head && idx < sizeof(s_rx_temp) - 1) {
        s_rx_temp[idx++] = s_rx_buf[tail];
        tail = (tail + 1) % RX_BUFFER_SIZE;
    }
    s_rx_temp[idx] = '\0';
    snprintf(timeout_msg, sizeof(timeout_msg), "No '%s' in %ums. Got: %.60s", expected, (unsigned int)timeout_ms, s_rx_temp);
    if (!s_log_quiet) {
        storage_log_debug("MODEM_TIMEOUT", timeout_msg);
    }
    return false;
}

/* One command and its answer, from an empty buffer */
static bool __attribute__((noinline)) ask(const char *cmd, const char *expected, uint32_t timeout_ms)
{
    clear_rx();
    send_raw(cmd);
    return wait_response(expected, timeout_ms, NULL, 0);
}

/* Socket 0 is closed before every connect and after every send, open or not: "+CIPCLOSE: 0,4 ERROR"
 * (not open) is the usual answer and means nothing */
static void close_socket_quiet(uint32_t wait_ms)
{
    s_log_quiet = true;
    send_raw("AT+CIPCLOSE=0\r\n");
    if (wait_ms > 0) {
        wait_response("OK", wait_ms, NULL, 0);
    }
    s_log_quiet = false;
}

static void parse_cops_operator(const char *cops_resp, char *out_carrier, size_t max_len)
{
    if (!cops_resp || !out_carrier || max_len == 0) return;

    const char *q1 = strchr(cops_resp, '\"');
    if (!q1) return;
    const char *q2 = strchr(q1 + 1, '\"');
    if (!q2) return;

    size_t len = q2 - (q1 + 1);
    if (len >= max_len) len = max_len - 1;

    char raw[32];
    strncpy(raw, q1 + 1, len);
    raw[len] = '\0';

    if (strcmp(raw, "40445") == 0 || strcmp(raw, "40552") == 0) {
        strncpy(out_carrier, "Airtel", max_len - 1);
    } else if (strcmp(raw, "40471") == 0 || strcmp(raw, "40475") == 0) {
        strncpy(out_carrier, "BSNL", max_len - 1);
    } else if (strcmp(raw, "40586") == 0 || strcmp(raw, "40587") == 0) {
        strncpy(out_carrier, "Jio", max_len - 1);
    } else if (strcmp(raw, "40411") == 0 || strcmp(raw, "40420") == 0) {
        strncpy(out_carrier, "Vi", max_len - 1);
    } else if (strncasecmp(raw, "airtel", 6) == 0) {
        strncpy(out_carrier, "Airtel", max_len - 1);
    } else if (strncasecmp(raw, "bsnl", 4) == 0 || strncasecmp(raw, "cellone", 7) == 0) {
        strncpy(out_carrier, "BSNL", max_len - 1);
    } else if (strncasecmp(raw, "jio", 3) == 0) {
        strncpy(out_carrier, "Jio", max_len - 1);
    } else if (strncasecmp(raw, "vodafone", 8) == 0 || strncasecmp(raw, "vi", 2) == 0 || strncasecmp(raw, "idea", 4) == 0) {
        strncpy(out_carrier, "Vi", max_len - 1);
    } else {
        strncpy(out_carrier, raw, max_len - 1);
    }
    out_carrier[max_len - 1] = '\0';
}

/* ESP32 flow: the server's clock is the reference. Correct the RTC only past the drift limit.
 * v6.9.63: 20 s after a delivered record (was 90), 15 s after a rejected one (was 45). A clock 60-89 s
 * fast sent before the server's +62 s and was refused once before it was put right; 1922 had drifted
 * to 38 s slow by 18 Nov. Corrections come at +62 s or later and are this small, so the step never
 * crosses a slot boundary. */
#define CLOCK_DRIFT_LIMIT_SEC           20
#define CLOCK_DRIFT_LIMIT_REJECTED_SEC  15
/* CTRL v1.11 keeping the time itself (its RTC chip failed) runs about 0.6% fast, 6 s a slot (001903,
 * 2026-11-13): at 90 s its slots were up to 1.5 minutes early. 15 s stays clear of the server time's
 * 1 s steps and the send delay, and is corrected about every third slot. Corrections come about a
 * minute after a boundary, so the step back never crosses one. */
#define CLOCK_DRIFT_LIMIT_SOFT_CLOCK_SEC 15

static long clock_drift_limit(bool rejected)
{
    if (intermcu_845_rtc_state() > 0) {
        return CLOCK_DRIFT_LIMIT_SOFT_CLOCK_SEC;
    }
    return rejected ? CLOCK_DRIFT_LIMIT_REJECTED_SEC : CLOCK_DRIFT_LIMIT_SEC;
}

static bool s_server_clock_sync = true;

/* Off while server 2 gets its copy in mode 2: only server 1, the reference, sets the clock */
void sim7600_set_server_clock_sync(bool on)
{
    s_server_clock_sync = on;
}

static void sync_clock_from_server(const char *http_response, bool rejected)
{
    if (!s_server_clock_sync) {
        return;
    }
    char server_ts[16];
    telemetry_data_t t;
    char msg[72];

    if (!intermcu_parse_server_time(http_response, server_ts, sizeof(server_ts))) {
        storage_log_debug("RTC", "No usable time in server reply");
        return;
    }

    bool have_clock = intermcu_get_telemetry(&t);
    long drift = have_clock ? intermcu_clock_drift_sec(t.present_time, server_ts) : -1;
    if (drift >= 0) {
        s_clock_drift = drift;
    }
    if (drift >= 0 && drift < clock_drift_limit(rejected)) {
        /* Every slot, so a card shows how fast this RTC really drifts */
        snprintf(msg, sizeof(msg), "Clock %lds from server, no change", drift);
        storage_log_debug("RTC", msg);
        return;
    }

    snprintf(msg, sizeof(msg), "RTC corrected from server: %.14s -> %s (drift %lds)",
             have_clock ? t.present_time : "none", server_ts, drift);
    storage_log_debug("RTC", msg);
    hal_power_sync_rtc(server_ts);
    intermcu_update_time(server_ts);
}

/* True if the LPC845's RTC is giving a believable time */
static bool clock_is_valid(void)
{
    telemetry_data_t t;
    return intermcu_get_telemetry(&t) && intermcu_clock_drift_sec(t.present_time, t.present_time) == 0;
}

/* ESP32 flow: the modem's clock may not have heard from the network, so it only sets the RTC
 * when the RTC has no valid time at all */
static bool read_network_ts14(char ts14[16]);

static bool sim7600_sync_time_step(void)
{
    if (clock_is_valid()) {
        return true;
    }

    char ts14[16];
    if (!read_network_ts14(ts14)) {     /* 7.07: hour and minute range-checked too */
        return false;
    }
    hal_power_sync_rtc(ts14);
    intermcu_update_time(ts14);
    storage_log_debug("RTC", "DS1338 RTC synced from cellular tower time");
    return true;
}

/* While sending is stopped (VARSHA STOP) no server answer corrects the clock, and a CTRL keeping
 * the time itself (RTC failed) gains about 6 s a slot. The network's time does it then, with the
 * server's rule: only past the drift limit. Its year is checked: a modem that hasn't heard the
 * network's time yet reads its own power-on default (1980/2000). */
/* The network's time from the modem (CCLK), as YYYYMMDDHHMMSS. False when the modem hasn't had it
 * yet: it then reads its own power-on default (1980/2000). */
static bool read_network_ts14(char ts14[16])
{
    char capture[96];
    clear_rx();
    send_raw("AT+CCLK?\r\n");
    if (!wait_response("+CCLK:", 2000, capture, sizeof(capture))) {
        return false;
    }
    char *p = strstr(capture, "+CCLK: \"");
    int yr = 0, mo = 0, da = 0, hr = 0, mi = 0, se = 0;
    if (!p || text_scan(p + 8, "%d/%d/%d,%d:%d:%d", &yr, &mo, &da, &hr, &mi, &se) < 6) {
        return false;
    }
    if (yr < 100) yr += 2000;
    if (yr < 2024 || yr > 2079 || mo < 1 || mo > 12 || da < 1 || da > 31 || hr > 23 || mi > 59 || se > 59) {
        return false;
    }
    snprintf(ts14, 16, "%04d%02d%02d%02d%02d%02d", yr, mo, da, hr, mi, se);
    return true;
}

void sim7600_correct_clock_from_network(void)
{
    char msg[80];
    char ts14[16];
    if (!read_network_ts14(ts14)) {
        storage_log_debug("RTC", "No network time yet: clock not checked");
        return;
    }
    telemetry_data_t t;
    bool have_clock = intermcu_get_telemetry(&t);
    long drift = have_clock ? intermcu_clock_drift_sec(t.present_time, ts14) : -1;
    if (drift >= 0 && drift < clock_drift_limit(false)) {
        snprintf(msg, sizeof(msg), "Clock %lds from network time, no change", drift);
        storage_log_debug("RTC", msg);
        return;
    }
    snprintf(msg, sizeof(msg), "Clock from network: %.14s -> %s (%lds)",
             have_clock ? t.present_time : "none", ts14, drift);
    storage_log_debug("RTC", msg);
    hal_power_sync_rtc(ts14);
    intermcu_update_time(ts14);
}

static void sim7600_ntp_sync_step(void)
{
    send_raw("AT+CNTP=\"time.google.com\",22\r\n");
    wait_response("OK", 2000, NULL, 0);

    clear_rx();
    send_raw("AT+CNTP\r\n");
    char capture[64];
    if (wait_response("+CNTP: 0", 8000, capture, sizeof(capture))) {
        storage_log_debug("NTP", "NTP network time synchronized successfully");
        sim7600_sync_time_step();
    }
}

/* The end of the SIM's number (ICCID), to tell one SIM from another; 0 when it was not read */
static uint32_t sim_tag(void)
{
    const char *id = s_modem_status.iccid;
    const size_t n = strlen(id);
    return (uint32_t)strtoul(n > 9 ? id + n - 9 : id, NULL, 10);
}

/* APN from the SIM (ESP32 get_network rules). An unknown SIM gets airtelgprs.com. */
/* The SIM's operator, from its ICCID/IMSI: data recovery tries only that operator's APNs */
typedef enum { APN_OP_UNKNOWN = 0, APN_OP_BSNL, APN_OP_AIRTEL, APN_OP_JIO, APN_OP_VI } apn_op_t;
static apn_op_t s_apn_op = APN_OP_UNKNOWN;
static bool s_sim_airtel_iot = false;   /* Airtel IoT/M2M SIM (by ICCID): see SMS_REJOIN_AIRTEL_IOT */

static const char *select_apn(const char *iccid, const char *imsi)
{
    static const char *const bsnl_iccid[] = {"89917", "89913", "89915"};
    static const char *const bsnl_imsi[] = {"40434", "40438", "40454", "40455", "40471", "40475", "40522", "40523", "40524"};
    const char *carrier = "";
    const char *apn = "airtelgprs.com";
    bool bsnl = false;

    for (size_t i = 0; i < sizeof(bsnl_iccid) / sizeof(bsnl_iccid[0]); i++) {
        bsnl = bsnl || (strncmp(iccid, bsnl_iccid[i], 5) == 0);
    }
    for (size_t i = 0; i < sizeof(bsnl_imsi) / sizeof(bsnl_imsi[0]); i++) {
        bsnl = bsnl || (strncmp(imsi, bsnl_imsi[i], 5) == 0);
    }

    s_apn_op = APN_OP_UNKNOWN;
    s_sim_airtel_iot = false;
    if (bsnl) {
        apn = "bsnlnet";
        carrier = "BSNL";
        s_apn_op = APN_OP_BSNL;
    } else if (strncmp(iccid, "899116", 6) == 0 || strncmp(iccid, "899110", 6) == 0 || strncmp(iccid, "899145", 6) == 0) {
        /* Airtel IoT/M2M SIMs */
        apn = "airteliot.com";
        carrier = "Airtel";
        s_apn_op = APN_OP_AIRTEL;
        s_sim_airtel_iot = true;
    } else if (strncmp(imsi, "40586", 5) == 0 || strncmp(imsi, "40587", 5) == 0) {
        apn = "jionet";
        carrier = "Jio";
        s_apn_op = APN_OP_JIO;
    } else if (strncmp(imsi, "40411", 5) == 0 || strncmp(imsi, "40420", 5) == 0) {
        apn = "www";
        carrier = "Vi";
        s_apn_op = APN_OP_VI;
    } else if (strncmp(imsi, "40445", 5) == 0 || strncmp(imsi, "40552", 5) == 0) {
        carrier = "Airtel";
        s_apn_op = APN_OP_AIRTEL;
    }

    if (carrier[0]) {
        strncpy(s_modem_status.carrier, carrier, sizeof(s_modem_status.carrier) - 1);
    }
    return apn;
}

/* Build 21: the APN that last delivered on this SIM is tried first (ESP32 apn_config.txt). A SIM the
 * rules above place wrongly (an Airtel M2M SIM outside the three known ICCID prefixes starts on
 * airtelgprs.com) paid a radio restart to reach the right APN in every slot; now once. Kept in
 * APN.DAT on the card as "<ICCID> <APN>", fixed length (the file is overwritten in place). With no
 * card, or another SIM, the rules decide as before. Never kept or used: airtelgprs.com for a known
 * Airtel M2M SIM (the ESP32's guard: a one-off fallback must not become that SIM's APN). */
static const char *const s_saved_apn_names[] = {"airteliot.com", "airtelgprs.com", "bsnlnet", "bsnlm2m", "jionet", "www", NULL};
static char s_saved_apn_iccid[24] = "";
static const char *s_saved_apn = NULL;      /* One of s_saved_apn_names, for s_saved_apn_iccid */
static bool s_saved_apn_loaded = false;

static void saved_apn_load(void)
{
    static char text[64];       /* Static: Modem task stack */
    char iccid[24] = "", name[20] = "";
    s_saved_apn_loaded = true;
    s_saved_apn = NULL;
    s_saved_apn_iccid[0] = '\0';
    if (!storage_state_load(APN_SAVED_FILENAME, text, sizeof(text)) || text_scan(text, "%23s %19s", iccid, name) != 2) {
        return;
    }
    for (int i = 0; s_saved_apn_names[i]; i++) {
        if (strcmp(name, s_saved_apn_names[i]) == 0) {
            s_saved_apn = s_saved_apn_names[i];
            strncpy(s_saved_apn_iccid, iccid, sizeof(s_saved_apn_iccid) - 1);
            s_saved_apn_iccid[sizeof(s_saved_apn_iccid) - 1] = '\0';
        }
    }
}

static bool saved_apn_refused(const char *apn)
{
    return s_sim_airtel_iot && strcmp(apn, "airtelgprs.com") == 0;
}

/* The APN to start with: the one remembered for this SIM, else by the rules */
static const char *apn_for_sim(const char *iccid, const char *imsi)
{
    const char *apn = select_apn(iccid, imsi);
    if (!s_saved_apn_loaded) {
        saved_apn_load();
    }
    if (s_saved_apn && iccid[0] && strcmp(iccid, s_saved_apn_iccid) == 0 && !saved_apn_refused(s_saved_apn)
        && strcmp(s_saved_apn, apn) != 0) {
        char msg[96];
        snprintf(msg, sizeof(msg), "APN %s last delivered on SIM %s: tried first", s_saved_apn, apn);
        storage_log_debug("APN", msg);
        apn = s_saved_apn;
    }
    return apn;
}

/* After a delivered record: remember the APN it went out on, if that isn't what is remembered */
static void saved_apn_note_delivery(void)
{
    static char text[64];
    const char *iccid = s_modem_status.iccid;
    const char *apn = NULL;
    for (int i = 0; s_saved_apn_names[i]; i++) {
        if (strcmp(s_active_apn, s_saved_apn_names[i]) == 0) {
            apn = s_saved_apn_names[i];
        }
    }
    if (!apn || !iccid[0] || !s_saved_apn_loaded || saved_apn_refused(apn)) {
        return;
    }
    if (s_saved_apn == apn && strcmp(iccid, s_saved_apn_iccid) == 0) {
        return;
    }
    snprintf(text, sizeof(text), "%-22.22s %-16.16s\r\n", iccid, apn);
    if (storage_state_save(APN_SAVED_FILENAME, text)) {
        s_saved_apn = apn;
        strncpy(s_saved_apn_iccid, iccid, sizeof(s_saved_apn_iccid) - 1);
        s_saved_apn_iccid[sizeof(s_saved_apn_iccid) - 1] = '\0';
        snprintf(text, sizeof(text), "APN %s remembered for this SIM", apn);
        storage_log_debug("APN", text);
    }
}

static bool s_sim_missing = false;
static bool s_modem_answered = false;   /* Answered AT since its last power-on: on, maybe with no network */

bool sim7600_sim_missing(void)
{
    return s_sim_missing;
}

bool sim7600_modem_answered(void)
{
    return s_modem_answered;
}

bool sim7600_power_on(void)
{
    if (s_modem_status.is_registered) {
        return true;
    }

    report_progress("MODEM POWER ON ");
    s_net_mode = 0;   /* Set again only if this power-on registers */

    /* 1. Turn ON 3.8V rail via LPC845 sentry command ($n2;) */
    modem_rail_on();

    /* 2. Select SIM holder J1A (P0.0 LOW) */
    LPC_GPIO0->FIOCLR = (1UL << PIN_SIM_SEL);       /* Driven LOW = Holder J1A */
    LPC_GPIO0->FIODIR |= (1UL << PIN_SIM_SEL);

    /* Ensure PWRKEY pin P0.1 is configured as output resting HIGH */
    LPC_GPIO0->FIODIR |= (1UL << PIN_PWR_KEY);
    LPC_GPIO0->FIOSET = (1UL << PIN_PWR_KEY);

    /* 3. Probe if modem is already running. One still booting from its rail is waited for
     * (MODEM_BOOT_WAIT_SEC), not pulsed. */
    bool modem_ready = ask("AT\r\n", "OK", 500);
    if (!modem_ready && modem_rail_age_sec() < MODEM_BOOT_WAIT_SEC) {
        report_progress("MODEM BOOTING...");
        while (!modem_ready && modem_rail_age_sec() < MODEM_BOOT_WAIT_SEC) {
            if (sim7600_is_cancel_requested()) return false;
            delay_ms(200);
            modem_ready = ask("AT\r\n", "OK", 800);
        }
    }
    if (modem_ready) {
        /* Answering: the SIM holder has been selected since boot (sim7600_init), so the 2 s settle
         * below isn't needed (v6.9.55 build 12: it added 2 s to every slot) */
        s_modem_answered = true;
        snprintf(s_rail_msg, sizeof(s_rail_msg), "Modem answered %lus after its power came on", (unsigned long)modem_rail_age_sec());
        storage_log_debug("MODEM", s_rail_msg);
    } else {
        /* Modem is asleep: pulse PWRKEY LOW for 500ms to boot SIM7600 */
        storage_log_debug("MODEM", "Modem idle, pulsing PWRKEY LOW (500ms) to power on...");
        LPC_GPIO0->FIOCLR = (1UL << PIN_PWR_KEY);
        delay_ms(500);
        LPC_GPIO0->FIOSET = (1UL << PIN_PWR_KEY);
        delay_ms(500);

        /* Allow SIM multiplexer and power supply 2.0s to settle */
        for (int i = 0; i < 20; i++) {
            if (sim7600_is_cancel_requested()) return false;
            delay_ms(100);
        }
    }

    /* 4. Probe modem with "AT" once per second up to 30s or until RDY/OK */
    report_progress("AT PROBING...   ");
    clear_rx();
    for (int i = 0; i < 30 && !modem_ready; i++) {
        if (sim7600_is_cancel_requested()) return false;
        send_raw("AT\r\n");
        if (wait_response("OK", 800, NULL, 0) || wait_response("RDY", 200, NULL, 0)) {
            modem_ready = true;
            s_modem_answered = true;
            break;
        }
        delay_ms(200);
    }

    if (!modem_ready) {
        storage_log_debug("MODEM", "Modem unresponsive to AT probes");
        report_progress("AT PROBE FAILED ");
        return false;
    }

    report_progress("MODEM READY     ");

    /* 4. Basic modem synchronization */
    send_raw("ATE0\r\n");               /* Echo OFF */
    wait_response("OK", 500, NULL, 0);
    send_raw("AT+CMEE=2\r\n");          /* Verbose error reporting */
    wait_response("OK", 500, NULL, 0);
    send_raw("AT+CGEREP=0\r\n");        /* Silence unsolicited packet domain reports */
    wait_response("OK", 500, NULL, 0);
    send_raw("AT+CREG=0\r\n");          /* Silence registration reports (ESP32 flow) */
    wait_response("OK", 500, NULL, 0);
    send_raw("AT+CEREG=0\r\n");
    wait_response("OK", 500, NULL, 0);
    send_raw("AT&D0\r\n");              /* Ignore DTR line to prevent PPP teardown */
    wait_response("OK", 500, NULL, 0);

    /* 5. Check SIM Card Readiness (AT+CPIN?) */
    report_progress("CHECKING SIM... ");
    char capture[256];
    bool sim_ready = false;
    int not_inserted = 0;
    for (int i = 0; i < 15; i++) {
        if (sim7600_is_cancel_requested()) return false;
        clear_rx();
        send_raw("AT+CPIN?\r\n");
        capture[0] = '\0';
        if (wait_response("+CPIN: READY", 1000, capture, sizeof(capture))) {
            sim_ready = true;
            break;
        }
        /* A definite "not inserted" three times running (the SIM is read in the first second or two):
         * no radio restart or longer wait will find it, so stop now instead of after about 30 s */
        not_inserted = strstr(capture, "not inserted") ? not_inserted + 1 : 0;
        if (not_inserted >= 3) {
            s_sim_missing = true;
            storage_log_debug("ERROR", "No SIM inserted: not trying to register");
            report_progress("NO SIM CARD     ");
            return false;
        }
        delay_ms(1000);
    }

    /* If SIM not ready after 15s, power-cycle radio via CFUN=0 / CFUN=1 once */
    if (!sim_ready) {
        storage_log_debug("MODEM", "SIM not ready, cycling radio CFUN=0 / CFUN=1");
        send_raw("AT+CFUN=0\r\n");
        wait_response("OK", 5000, NULL, 0);
        delay_ms(1000);
        send_raw("AT+CFUN=1\r\n");
        wait_response("OK", 5000, NULL, 0);
        delay_ms(2000);

        /* Still nothing: no SIM can register, so don't spend the battery trying */
        for (int i = 0; i < 5 && !sim_ready; i++) {
            sim_ready = ask("AT+CPIN?\r\n", "+CPIN: READY", 1000);
            if (!sim_ready) {
                delay_ms(1000);
            }
        }
        if (!sim_ready) {
            s_sim_missing = true;
            storage_log_debug("ERROR", "No usable SIM: not trying to register");
            report_progress("NO SIM CARD     ");
            return false;
        }
    }
    s_sim_missing = false;

    report_progress("SIM READY       ");

    /* 6. Read ICCID and IMSI for Smart APN Resolution */
    char imsi[20] = "";
    clear_rx();
    send_raw("AT+CICCID\r\n");
    if (wait_response("+ICCID:", 2000, capture, sizeof(capture))) {
        char *p = strstr(capture, "+ICCID: ");
        if (p) {
            text_scan(p, "+ICCID: %20s", s_modem_status.iccid);
        }
    }

    clear_rx();
    send_raw("AT+CIMI\r\n");
    if (wait_response("OK", 2000, capture, sizeof(capture))) {
        char *p = capture;
        while (*p && (*p < '0' || *p > '9')) p++;
        if (*p) {
            text_scan(p, "%15s", imsi);
        }
    }

    const char *apn = apn_for_sim(s_modem_status.iccid, imsi);

    char log_apn[64];
    snprintf(log_apn, sizeof(log_apn), "APN Selected: %s (IMSI: %s, ICCID: %s)", apn, imsi, s_modem_status.iccid);
    storage_log_debug("APN", log_apn);

    /* PDP context 1 and the socket context, before the search (the modem attaches with them).
     * Build 21: written only where they differ: see set_pdp_contexts() */
    s_active_apn = apn;
    s_bearer_ready = false;
    set_pdp_contexts(apn);

    /* 7. Radio mode, learned per site (net_policy.c): 4G first, for about twice its usual registration
     * time; where 2G is what works, a short 4G look or none, with a full 4G search every 16th power-on.
     * The state is RATMODE.DAT on SD (fixed length); with no card, the one note in flash (7.07). */
    char rat_saved[NET_POLICY_TEXT_LEN + 8] = "";
    if (storage_state_load(RAT_MODE_FILENAME, rat_saved, sizeof(rat_saved))) {
        net_policy_parse(&s_net, rat_saved);
    } else {
        const flash_log_page_t *last = flash_log_newest_record();
        net_policy_no_file(&s_net, flash_nvram_get_use_2g(sim_tag()), last ? last->slot_id : 0, flash_log_in_outage());
    }
    char old_op[6];
    memcpy(old_op, s_net.op, sizeof(old_op));
    if (net_policy_set_operator(&s_net, imsi)) {
        snprintf(capture, sizeof(capture), "SIM operator %s -> %.5s: radio learning restarts", old_op, imsi);
        storage_log_debug("MODEM", capture);
    }
    const net_plan_t plan = net_policy_plan(&s_net);
    bool searched_4g = plan.search_4g;
    portTickType mode_switch_tick = 0;
    int rat_mode = plan.search_4g ? 38 : 13;
    char rat_cmd[20];
    snprintf(rat_cmd, sizeof(rat_cmd), "AT+CNMP=%d\r\n", rat_mode);
    s_rat_unsure = false;
    set_rat_mode(rat_cmd);
    snprintf(capture, sizeof(capture), plan.search_4g ? "Searching 4G for up to %us%s" : "4G no use here lately: straight to 2G",
             (unsigned)plan.wait_4g_sec, plan.full_probe ? " (full 4G check)" : "");
    storage_log_debug("MODEM", capture);

    /* 8. Registration. Data needs 4G (CEREG) or packet (CGREG) registration: CREG alone is voice and
     * SMS only, and a send then fails after a long wait (1922, 13:15 on 2026-11-08). So with CREG
     * alone it waits a few seconds more for data, then goes on anyway (SMS still works). */
    report_progress("SEARCHING NET...");
    bool registered = false;
    int reg_mode = 0;
    uint8_t sec_to_4g = 0;
    const portTickType search_begin = xTaskGetTickCount();
    portTickType voice_only_since = 0;
    bool cgreg_not_lte_logged = false;
    /* The mode is the one the modem was held to when it registered: in 4G-only mode it can only be on
     * 4G, whichever of CEREG/CGREG/CREG reports it first (BIHAR's modem answers CGREG on LTE) */
    #define MODE_NOW() ((rat_mode == 38) ? NET_4G : NET_2G)
    for (int i = 0; i < 25; i++) {
        if (sim7600_is_cancel_requested()) return false;
        uint32_t searched_sec = (uint32_t)((xTaskGetTickCount() - search_begin) / configTICK_RATE_HZ);

        /* 4G skipped as no use here, but 2G isn't answering either (switched off, or another operator's
         * SIM): 4G gets the rest of this search rather than waiting hours for the next full check */
        if (rat_mode == 13 && !searched_4g && searched_sec >= NET_2G_ONLY_WAIT_SEC) {
            rat_mode = 38;
            searched_4g = true;
            mode_switch_tick = xTaskGetTickCount();
            snprintf(rat_cmd, sizeof(rat_cmd), "AT+CNMP=%d\r\n", rat_mode);
            snprintf(capture, sizeof(capture), "No 2G after %lus: trying 4G", (unsigned long)searched_sec);
            storage_log_debug("MODEM", capture);
            set_rat_mode(rat_cmd);
        } else if (rat_mode == 38 && plan.search_4g && searched_sec >= plan.wait_4g_sec) {
            rat_mode = 13;
            snprintf(rat_cmd, sizeof(rat_cmd), "AT+CNMP=%d\r\n", rat_mode);
            snprintf(capture, sizeof(capture), "No 4G after %lus: trying 2G", (unsigned long)searched_sec);
            storage_log_debug("MODEM", capture);
            set_rat_mode(rat_cmd);
        }

        clear_rx();
        send_raw("AT+CEREG?\r\n");
        bool cereg_answered = wait_response("+CEREG: ", 800, capture, sizeof(capture));
        if (cereg_answered && rat_mode == 38 && strstr(capture, "+CEREG: 0,3")) {
            /* The network refused 4G registration (1922, 17:45): waiting out the 4G time can't help */
            rat_mode = 13;
            snprintf(rat_cmd, sizeof(rat_cmd), "AT+CNMP=%d\r\n", rat_mode);
            storage_log_debug("MODEM", "4G registration denied by the network: trying 2G now");
            set_rat_mode(rat_cmd);
            continue;
        }
        if (cereg_answered && rat_mode == 13 && (strstr(capture, ",1") || strstr(capture, ",5"))) {
            /* v6.9.63: in 2G-only mode this is the LTE registration the modem booted on, not yet dropped
             * (1922, 18 Nov 11:31: "straight to 2G", then CEREG 0,1 taken as LTE at once; data took 17 s
             * while the radio changed, and the plan learned 4G works). Waits for the 2G answer below. */
            if (!cgreg_not_lte_logged) {
                cgreg_not_lte_logged = true;
                storage_log_debug("MODEM", "CEREG is old 4G: waiting for 2G");
            }
        } else if (cereg_answered && (strstr(capture, ",1") || strstr(capture, ",5"))) {
            registered = true;
            reg_mode = NET_4G;
            sec_to_4g = (uint8_t)(((xTaskGetTickCount() - (mode_switch_tick ? mode_switch_tick : search_begin)) / configTICK_RATE_HZ) + 1);
            storage_log_debug("MODEM", "Registered on LTE (+CEREG: 1/5)");
            break;
        }

        clear_rx();
        send_raw("AT+CGREG?\r\n");
        if (wait_response("+CGREG: ", 800, capture, sizeof(capture)) && (strstr(capture, ",1") || strstr(capture, ",5"))) {
            /* v6.9.55 (build 11): in 4G-only mode CGREG can still be the old 3G registration the modem
             * powered up on (001903, 15 Nov 11:31: the 11:16 SMS listening ended on 3G; CNMP=38, then
             * CEREG 0,4 + CGREG 0,1 taken as LTE, COPS showed act 2, CGACT "no network service", 80 s
             * lost). Accept it only if COPS shows the modem really is on LTE (act 7). */
            /* v6.9.63: and in 2G-only mode, only if COPS shows it has left LTE (act not 7) */
            char cops[96];
            clear_rx();
            send_raw("AT+COPS?\r\n");
            const char *act = wait_response("+COPS:", 1500, cops, sizeof(cops)) ? strrchr(cops, ',') : NULL;
            if (rat_mode == 13 && act != NULL && act[1] == '7') {
                delay_ms(1000);
                continue;
            }
            if (rat_mode == 38) {
                if (act == NULL || act[1] != '7') {
                    if (!cgreg_not_lte_logged) {
                        cgreg_not_lte_logged = true;
                        storage_log_debug("MODEM", "CGREG on old 3G/2G: waiting for 4G");
                    }
                    delay_ms(1000);
                    continue;
                }
            }
            registered = true;
            reg_mode = MODE_NOW();
            storage_log_debug("MODEM", rat_mode == 38 ? "Registered on LTE (+CGREG: 1/5 in 4G-only mode)" : "Registered on GPRS (+CGREG: 1/5)");
            break;
        }

        clear_rx();
        send_raw("AT+CREG?\r\n");
        if (wait_response("+CREG: ", 800, capture, sizeof(capture)) && (strstr(capture, ",1") || strstr(capture, ",5"))) {
            if (voice_only_since == 0) {
                voice_only_since = xTaskGetTickCount();
                storage_log_debug("MODEM", "CREG only: waiting for data registration");
            } else if ((xTaskGetTickCount() - voice_only_since) / configTICK_RATE_HZ >= NET_VOICE_ONLY_WAIT_SEC) {
                registered = true;
                reg_mode = MODE_NOW();
                storage_log_debug("MODEM", "Registered (+CREG: 1/5) without data registration");
                break;
            }
        }

        delay_ms(1000);
    }

    #undef MODE_NOW
    if (reg_mode == NET_4G && sec_to_4g == 0) {
        sec_to_4g = (uint8_t)(((xTaskGetTickCount() - (mode_switch_tick ? mode_switch_tick : search_begin)) / configTICK_RATE_HZ) + 1);
    }
    if (registered) {
        report_progress("NET REGISTERED  ");
        /* Build 12: what sets the CTRL's slot wake delay (SLOT_WAKE_DELAY_100MS) */
        snprintf(s_rail_msg, sizeof(s_rail_msg), "Registered %lus after the modem's power came on", (unsigned long)modem_rail_age_sec());
        storage_log_debug("MODEM", s_rail_msg);
    } else {
        report_progress("NO NETWORK      ");
        storage_log_debug("MODEM", "Network registration timeout!");
    }
    s_net_mode = reg_mode;
    if (!s_rat_unsure) {
        net_policy_registered(&s_net, searched_4g, reg_mode, sec_to_4g);
        save_net_policy();
    }

    /* 9. Read Signal Quality (AT+CSQ) */
    report_progress("READING CSQ...  ");
    /* Build 15: 99 means "not measured yet", which the modem answers just after it changes between
     * 2G and 4G (001903 on Airtel, 16 Nov 09:46: asked in the second it registered on LTE, and the
     * record went out with -113). Asked again, 1 s apart, 3 more times at most; only when registered.
     * Build 18: CSQ_RETRY_MAX more times (10). 1922, 16 Nov 17:16: just after 2G to LTE it answered
     * 99 all 4 times in 3 s and that record too went out with -113. */
    for (int tries = 0; tries <= CSQ_RETRY_MAX; tries++) {
        int csq = 99, ber = 99;
        clear_rx();
        send_raw("AT+CSQ\r\n");
        if (wait_response("+CSQ:", 1000, capture, sizeof(capture))) {
            char *p = strstr(capture, "+CSQ: ");
            if (p) {
                text_scan(p, "+CSQ: %d,%d", &csq, &ber);
                s_modem_status.csq_val = csq;
                s_modem_status.csq_dbm = (csq == 99) ? -113 : (-113 + 2 * csq);
                char csq_msg[48];
                snprintf(csq_msg, sizeof(csq_msg), "CSQ: %d (%d dBm)", csq, s_modem_status.csq_dbm);
                storage_log_debug("MODEM", csq_msg);
            }
        }
        if (csq != 99 || !registered || tries == CSQ_RETRY_MAX) {
            break;
        }
        hal_power_heartbeat();
        delay_ms(1000);
    }

    /* 10. Synchronize time from cellular network base station (NITZ) and query carrier */
    if (registered) {
        send_raw("AT+CTZU=1\r\n"); /* Enable auto network time zone & time */
        wait_response("OK", 1000, NULL, 0);

        send_raw("AT+COPS=3,0\r\n");
        wait_response("OK", 1000, NULL, 0);

        clear_rx();
        send_raw("AT+COPS?\r\n");
        if (wait_response("+COPS:", 1500, capture, sizeof(capture))) {
            parse_cops_operator(capture, s_modem_status.carrier, sizeof(s_modem_status.carrier));
        }

        sim7600_sync_time_step();
    }

    s_modem_status.is_registered = registered;
    return registered;
}

typedef enum {
    MODEM_ST_UNINIT = 0,
    MODEM_ST_PROBING,
    MODEM_ST_CONFIGURING,
    MODEM_ST_RUNNING
} modem_worker_state_t;

static modem_worker_state_t s_worker_state = MODEM_ST_UNINIT;
static bool s_time_synced_flag = false;
static uint32_t s_cclk_poll_counter = 0;

/* 7.07, low battery: the rail the CTRL switched on with this board goes off again, before the modem draws much */
void sim7600_rail_cut(void)
{
    hal_power_modem_off();
    s_rail_cut = true;
    s_worker_state = MODEM_ST_UNINIT;
}

void sim7600_power_off(void)
{
    if (s_rail_cut) {
        return;     /* Off already */
    }
    /* v6.9.55: an SMS that just arrived still needs its acknowledgement to reach the network */
    if (sms_arrived_within(SMS_QUIET_MS)) {
        storage_log_debug("SMS", "SMS arrived: power-off waits for its ack");
        wait_sms_quiet(SMS_QUIET_MS, SMS_QUIET_MS);
    }
    storage_log_debug("MODEM", "Powering down SIM7600 cellular engine...");
    const bool was_answering = s_modem_answered;
    s_modem_answered = false;
    s_pdp_set_apn = NULL;

    clear_rx();
    close_socket_quiet(500);

    ask("AT+NETCLOSE\r\n", "OK", 500);

    /* Build 20: the modem keeps its radio mode over power-off. Left in automatic mode (SMS listening,
     * LCD-on sessions), it starts the next slot in that mode and is switched to 4G-only about 23 s
     * later; on BSNL it then showed 4G registered but refused data ("no network service") in 29 of 38
     * slots, 13-25 s each (1922, 16-17 Nov, every slot listening). So it goes off in the mode the
     * next power-on asks for first. The plan is worked out on a copy: the learning isn't touched. */
    if (was_answering && s_radio_mode_auto) {
        net_policy_t peek = s_net;
        const bool to_4g = (peek.primary == 0) || net_policy_plan(&peek).search_4g;
        const bool taken = ask(to_4g ? "AT+CNMP=38\r\n" : "AT+CNMP=13\r\n", "OK", 1000);
        storage_log_debug("MODEM", !taken ? "Radio mode not set back before power-off (no OK)"
                                   : (to_4g ? "Radio mode set back to 4G-only for the next power-on"
                                            : "Radio mode set back to 2G-only for the next power-on"));
        s_radio_mode_auto = false;
    }

    /* Software Power Off: AT+CPOF */
    bool cpof_ok = ask("AT+CPOF\r\n", "OK", 3000) || wait_response("MS OFF", 1000, NULL, 0);

    /* Hardware fallback: pulse PWRKEY (P0.1) LOW for 2.5s if AT+CPOF failed */
    if (!cpof_ok) {
        storage_log_debug("MODEM", "CPOF unconfirmed: PWRKEY 2.5s");
        LPC_GPIO0->FIOCLR = (1UL << PIN_PWR_KEY);
        delay_ms(2500);
        LPC_GPIO0->FIOSET = (1UL << PIN_PWR_KEY);
        delay_ms(500);
    } else {
        /* Ensure PWRKEY returns to resting HIGH */
        LPC_GPIO0->FIOSET = (1UL << PIN_PWR_KEY);
        delay_ms(500);
    }

    /* Cut 3.8V rail via LPC845 sentry ($f2;) */
    hal_power_modem_off();
    s_rail_cut = true;

    /* Reset worker state so supervisor does not poll while powered down */
    s_worker_state = MODEM_ST_UNINIT;
    s_bearer_ready = false;
    s_modem_status.is_registered = false;
    s_modem_status.is_pdp_active = false;
    s_modem_status.csq_val = 99;
    s_modem_status.csq_dbm = -113;
    strncpy(s_modem_status.carrier, "OFFLINE", sizeof(s_modem_status.carrier) - 1);
    storage_log_debug("MODEM", "SIM7600 power down complete. NETLIGHT off.");
}

void sim7600_worker_step(void)
{
    if (!sim7600_acquire(100)) return;

    char capture[256];

    switch (s_worker_state) {
        case MODEM_ST_UNINIT:
            modem_rail_on();
            LPC_GPIO0->FIOCLR = (1UL << PIN_SIM_SEL);
            LPC_GPIO0->FIODIR |= (1UL << PIN_SIM_SEL);
            LPC_GPIO0->FIODIR |= (1UL << PIN_PWR_KEY);
            LPC_GPIO0->FIOSET = (1UL << PIN_PWR_KEY);

            /* Check if already responsive; if not, pulse PWRKEY LOW for 500ms. Not while it may
             * still be booting from its rail (build 12): it is asked again next step instead. */
            if (!ask("AT\r\n", "OK", 400)) {
                if (modem_rail_age_sec() < MODEM_BOOT_WAIT_SEC) {
                    break;      /* Still UNINIT: probed again next step */
                }
                LPC_GPIO0->FIOCLR = (1UL << PIN_PWR_KEY);
                delay_ms(500);
                LPC_GPIO0->FIOSET = (1UL << PIN_PWR_KEY);
                delay_ms(500);
            }
            s_worker_state = MODEM_ST_PROBING;
            break;

        case MODEM_ST_PROBING:
            if (ask("AT\r\n", "OK", 400) || wait_response("RDY", 200, NULL, 0)) {
                storage_log_debug("MODEM", "SIM7600 responsive to AT probes");
                s_worker_state = MODEM_ST_CONFIGURING;
            }
            break;

        case MODEM_ST_CONFIGURING: {
            send_raw("ATE0\r\n");
            wait_response("OK", 500, NULL, 0);
            send_raw("AT+CMEE=2\r\n");
            wait_response("OK", 500, NULL, 0);
            send_raw("AT+CGEREP=0\r\n");
            wait_response("OK", 500, NULL, 0);
            send_raw("AT&D0\r\n");
            wait_response("OK", 500, NULL, 0);
            send_raw("AT+CTZU=1\r\n");
            wait_response("OK", 500, NULL, 0);
            send_raw("AT+COPS=3,0\r\n");
            wait_response("OK", 500, NULL, 0);
            send_raw("AT+CNMP=2\r\n");
            s_radio_mode_auto = true;
            wait_response("OK", 1000, NULL, 0);

            /* Read ICCID and IMSI for smart APN resolution */
            clear_rx();
            send_raw("AT+CICCID\r\n");
            if (wait_response("+ICCID:", 1500, capture, sizeof(capture))) {
                char *p = strstr(capture, "+ICCID: ");
                if (p) text_scan(p, "+ICCID: %20s", s_modem_status.iccid);
            }

            char imsi[20] = "";
            clear_rx();
            send_raw("AT+CIMI\r\n");
            if (wait_response("OK", 1500, capture, sizeof(capture))) {
                char *p = capture;
                while (*p && (*p < '0' || *p > '9')) p++;
                if (*p) text_scan(p, "%15s", imsi);
            }

            const char *apn = apn_for_sim(s_modem_status.iccid, imsi);

            char apn_cmd[64];
            s_active_apn = apn;
            s_bearer_ready = false;
            snprintf(apn_cmd, sizeof(apn_cmd), "AT+CGDCONT=1,\"IP\",\"%s\"\r\n", apn);
            ask(apn_cmd, "OK", 1500);

            char sock_cmd[64];
            snprintf(sock_cmd, sizeof(sock_cmd), "AT+CGSOCKCONT=1,\"IP\",\"%s\"\r\n", apn);
            ask(sock_cmd, "OK", 1500);

            send_raw("AT+CSOCKSETPN=1\r\n");
            wait_response("OK", 1000, NULL, 0);

            s_worker_state = MODEM_ST_RUNNING;
            storage_log_debug("MODEM", "SIM7600 background supervisor active");
            break;
        }

        case MODEM_ST_RUNNING: {
            /* 1. Poll CSQ */
            clear_rx();
            send_raw("AT+CSQ\r\n");
            if (wait_response("+CSQ:", 800, capture, sizeof(capture))) {
                int csq = 99, ber = 99;
                char *p = strstr(capture, "+CSQ: ");
                if (p) {
                    text_scan(p, "+CSQ: %d,%d", &csq, &ber);
                    s_modem_status.csq_val = csq;
                    s_modem_status.csq_dbm = (csq == 99) ? -113 : (-113 + 2 * csq);
                }
            }

            /* 2. Poll Registration Status (CEREG / CREG / CGREG) */
            bool reg = false;
            clear_rx();
            send_raw("AT+CEREG?\r\n");
            if (wait_response("+CEREG: ", 800, capture, sizeof(capture))) {
                if (strstr(capture, ",1") || strstr(capture, ",5")) reg = true;
            }
            if (!reg) {
                clear_rx();
                send_raw("AT+CREG?\r\n");
                if (wait_response("+CREG: ", 800, capture, sizeof(capture))) {
                    if (strstr(capture, ",1") || strstr(capture, ",5")) reg = true;
                }
            }
            if (!reg) {
                clear_rx();
                send_raw("AT+CGREG?\r\n");
                if (wait_response("+CGREG: ", 800, capture, sizeof(capture))) {
                    if (strstr(capture, ",1") || strstr(capture, ",5")) reg = true;
                }
            }
            s_modem_status.is_registered = reg;

            /* 3. If registered, query live Carrier and NITZ clock */
            if (reg) {
                /* Poll Carrier Name */
                clear_rx();
                send_raw("AT+COPS?\r\n");
                if (wait_response("+COPS:", 1000, capture, sizeof(capture))) {
                    parse_cops_operator(capture, s_modem_status.carrier, sizeof(s_modem_status.carrier));
                }

                /* Poll Cellular Clock (NITZ) */
                s_cclk_poll_counter++;
                if (!s_time_synced_flag || (s_cclk_poll_counter % 60 == 0)) {
                    if (sim7600_sync_time_step()) {
                        s_time_synced_flag = true;
                    } else if (!s_time_synced_flag && s_cclk_poll_counter >= 3) {
                        /* Fallback to NTP if tower does not broadcast NITZ */
                        sim7600_ntp_sync_step();
                    }
                }

                /* Check incoming SMS */
                telemetry_data_t t;
                if (intermcu_get_telemetry(&t)) {
                    sim7600_check_incoming_sms(&t, false);
                }
            } else {
                /* If not registered, reset carrier name to searching */
                if (s_modem_status.carrier[0] == '\0') {
                    strncpy(s_modem_status.carrier, "SEARCHING", sizeof(s_modem_status.carrier) - 1);
                }
            }
            break;
        }

        default:
            s_worker_state = MODEM_ST_UNINIT;
            break;
    }
    sim7600_release();
}

static bool apn_field_is(const char *field, const char *apn)
{
    size_t n = strlen(apn);
    for (size_t i = 0; i < n; i++) {
        char x = field[i], y = apn[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (x != y) {
            return false;
        }
    }
    /* The carrier may add ".mncNNN.mccNNN.gprs" */
    return field[n] == '\0' || field[n] == ',' || field[n] == '"' || field[n] == '.' || field[n] == '\r' || field[n] == '\n';
}

/* The carrier's own view of the data connection: the APN and address really in use. Returns false
 * only when it is plainly on another of the APNs this firmware sets (left in the modem from another
 * SIM); an APN name the carrier reports in its own words counts as fine, so it never costs a radio
 * restart. apn NULL: just log it. */
static bool log_bearer_details_apn(const char *apn)
{
    static const char *const known[] = {"airteliot.com", "airtelgprs.com", "bsnlnet", "bsnlm2m", "jionet", NULL};
    char reply[160] = "";
    clear_rx();
    send_raw("AT+CGCONTRDP=1\r\n");
    wait_response("OK", 3000, reply, sizeof(reply));
    if (!apn || !apn[0]) {
        return true;
    }
    /* +CGCONTRDP: <cid>,<bearer id>,<apn>,... */
    const char *field = strstr(reply, "+CGCONTRDP:");
    field = field ? strchr(field, ',') : NULL;
    field = field ? strchr(field + 1, ',') : NULL;
    if (!field) {
        return true;
    }
    field++;
    if (*field == '"') {
        field++;
    }
    if (apn_field_is(field, apn)) {
        return true;
    }
    for (int i = 0; known[i]; i++) {
        if (apn_field_is(field, known[i])) {
            return false;
        }
    }
    return true;
}

static void log_bearer_details(void)
{
    (void)log_bearer_details_apn(NULL);
}

/* Build 21: the modem keeps its PDP contexts in its own flash, and this ran in full twice in every
 * slot (192 times a day): CID 1 and the socket context written again unchanged, CID 5 deleted, CIDs
 * 8 and 9 blanked. Now the list is read once and only what differs is written (the ESP32's
 * read-before-write rule); on a unit in service that is nothing. The socket context and
 * AT+CSOCKSETPN are sent once per power-on and APN (they can't be read back in the same list).
 * Returns true if CID 1 was written. */
#define CGACT_RETRY_GAP_MS 5000
/* v6.9.63: first try's wait, was 25 s. 1922, 18 Nov 09:16 (2G): no answer in 25 s, then the retry was
 * OK in under 1 s; a late first answer is no loss, as the retry finds the context up. The second try
 * keeps the full 25 s. */
#define CGACT_FIRST_WAIT_MS 12000

static bool __attribute__((noinline)) set_pdp_contexts(const char *apn)
{
    static char list[512];      /* Static: Modem task stack. The list is about 300 characters. */
    const char *pdp_type = (strcmp(apn, "jionet") == 0) ? "IPV4V6" : "IP";
    char cmd[64];
    bool wrote_cid1 = false;

    list[0] = '\0';
    clear_rx();
    send_raw("AT+CGDCONT?\r\n");
    const bool listed = wait_response("OK", 2000, list, sizeof(list));

    /* The ESP32 blanks these side channels. CID 5 came from older firmware here: delete it. */
    if (!listed || strstr(list, "+CGDCONT: 5,")) {
        ask("AT+CGDCONT=5\r\n", "OK", 1000);
    }
    if (!listed || !strstr(list, "+CGDCONT: 8,\"IP\",\"\"")) {
        ask("AT+CGDCONT=8,\"IP\",\"\"\r\n", "OK", 1000);
    }
    if (!listed || !strstr(list, "+CGDCONT: 9,\"IP\",\"\"")) {
        ask("AT+CGDCONT=9,\"IP\",\"\"\r\n", "OK", 1000);
    }
    snprintf(cmd, sizeof(cmd), "+CGDCONT: 1,\"%s\",\"%s\"", pdp_type, apn);
    if (!listed || !strstr(list, cmd)) {
        snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"%s\",\"%s\"\r\n", pdp_type, apn);
        ask(cmd, "OK", 3000);
        wrote_cid1 = true;
    }

    snprintf(cmd, sizeof(cmd), "AT+CGSOCKCONT=1,\"%s\",\"%s\"\r\n", pdp_type, apn);
    ask(cmd, "OK", 2000);
    ask("AT+CSOCKSETPN=1\r\n", "OK", 1000);
    s_pdp_set_apn = apn;
    return wrote_cid1;
}

/* ESP32 try_activate_apn, plus AT+CGSOCKCONT and AT+CSOCKSETPN, which the SIM7600's own socket
 * stack needs. CID 1's APN is only rewritten if it differs: this runs up to 96 times a day, and
 * the modem keeps it in flash. */
static bool __attribute__((noinline)) activate_apn(const char *apn)
{
    char reply[256] = "";
    char log_msg[72];

    snprintf(log_msg, sizeof(log_msg), "Activating data connection on APN %s", apn);
    storage_log_debug("APN", log_msg);
    report_progress("ACTIVATING DATA ");

    /* Build 21: already set for this APN at this power-on (before the search): nothing to send */
    if (s_pdp_set_apn != apn && set_pdp_contexts(apn)) {
        delay_ms(800);
    }

    /* Two tries, with an attach between. BSNL's "no network service" on 1922 (2026-11-09) cleared on
     * the second try once (10:45); 3 times only the radio restart that follows cleared it, and 5
     * tries over 13 s (v6.9.24, 14:00) didn't help, so more tries only add time.
     * Build 21: the second try comes CGACT_RETRY_GAP_MS after a refusal (was 2-5 s, by how long
     * AT+CGATT took). 1922, 16-17 Nov, BSNL 4G: tried again 5 s after "no network service" it worked
     * 14 times of 14; 2 s after, it failed 15 times of 15 and the radio restart cost 22 s. The ESP32
     * notes say the same of BSNL (registered, data not ready for 3-5 s). A try that timed out (25 s)
     * goes on as before. */
    bool active = false;
    for (int attempt = 0; attempt < 2 && !active; attempt++) {
        clear_rx();
        const portTickType asked = xTaskGetTickCount();
        send_raw("AT+CGACT=1,1\r\n");
        active = wait_response("OK", attempt == 0 ? CGACT_FIRST_WAIT_MS : 25000, NULL, 0);
        if (!active && attempt == 0) {
            const portTickType refused = xTaskGetTickCount();
            const bool quick_refusal = (refused - asked) < (5000 / portTICK_RATE_MS);
            ask("AT+CGATT=1\r\n", "OK", 3000);
            delay_ms(1500);
            while (quick_refusal && (xTaskGetTickCount() - refused) < (CGACT_RETRY_GAP_MS / portTICK_RATE_MS)) {
                delay_ms(250);
            }
        }
    }

    /* A SIM7600 can answer ERROR when CID 1 is already up, so ask rather than assume */
    if (!active) {
        reply[0] = '\0';
        clear_rx();
        send_raw("AT+CGACT?\r\n");
        active = wait_response("OK", 3000, reply, sizeof(reply)) && strstr(reply, "+CGACT: 1,1");
    }
    if (!active) {
        storage_log_debug("APN", "Data connection did not activate");
        return false;
    }

    /* After a cold start the address can take a few seconds to arrive */
    for (int i = 0; i < 8; i++) {
        delay_ms(i == 0 ? 1000 : 2500);
        reply[0] = '\0';
        clear_rx();
        send_raw("AT+CGPADDR=1\r\n");
        if (wait_response("OK", 3000, reply, sizeof(reply)) && !strstr(reply, "0.0.0.0")) {
            return true;
        }
    }
    storage_log_debug("APN", "No IP address after 20s: failed");
    return false;
}

/* An attached LTE modem keeps the APN it attached with, so the radio restarts for the change.
 * AT+CFUN=4 rather than 0: at 0 the SIM drops out and AT+CGDCONT answers ERROR. */
static bool __attribute__((noinline)) reattach_on_apn(const char *apn)
{
    char cmd[64];
    char reg[64];

    ask("AT+NETCLOSE\r\n", "+NETCLOSE", 3000);

    ask("AT+CFUN=4\r\n", "OK", 5000);
    delay_ms(1000);

    snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"%s\",\"%s\"\r\n", (strcmp(apn, "jionet") == 0) ? "IPV4V6" : "IP", apn);
    ask(cmd, "OK", 3000);

    ask("AT+CFUN=1\r\n", "OK", 5000);

    s_active_apn = apn;
    s_bearer_ready = false;
    s_pdp_set_apn = NULL;       /* The socket context is set for the new APN by activate_apn() */

    for (int i = 0; i < 15; i++) {
        delay_ms(2000);
        for (int which = 0; which < 2; which++) {
            reg[0] = '\0';
            clear_rx();
            send_raw(which ? "AT+CGREG?\r\n" : "AT+CEREG?\r\n");
            if (wait_response(which ? "+CGREG:" : "+CEREG:", 1500, reg, sizeof(reg)) && (strstr(reg, ",1") || strstr(reg, ",5"))) {
                return true;
            }
        }
    }
    storage_log_debug("APN", "Did not register on this APN");
    return false;
}

/* The SIM's APN; then a fresh attach on that same APN (what cleared "no network service" on 1922 after
 * BSNL 4G denied it, 2026-11-08); then only that operator's other APNs. Another operator's APN can't
 * work on a known SIM, and each try restarts the radio, so the full list is kept for a SIM whose
 * operator isn't known. Then a CGATT reset. The whole search stops after about 3 minutes. */
#define BEARER_SEARCH_MAX_TICKS (180000 / portTICK_RATE_MS)

static void __attribute__((noinline)) ensure_bearer(void)
{
    static const char *const all_apns[] = {"airteliot.com", "airtelgprs.com", "bsnlnet", "jionet", "bsnlm2m", NULL};
    static const char *const bsnl_apns[] = {"bsnlnet", "bsnlm2m", NULL};
    static const char *const airtel_apns[] = {"airteliot.com", "airtelgprs.com", NULL};
    static const char *const one_apn[] = {NULL};     /* Jio, Vi: their own APN only */
    const char *const *fallback_apns = (s_apn_op == APN_OP_UNKNOWN) ? all_apns :
                                       (s_apn_op == APN_OP_BSNL) ? bsnl_apns :
                                       (s_apn_op == APN_OP_AIRTEL) ? airtel_apns : one_apn;

    if (s_bearer_ready) {
        return;
    }

    const char *primary = s_active_apn;
    portTickType start = xTaskGetTickCount();

    s_bearer_ready = primary[0] && activate_apn(primary);
    bool details_logged = s_bearer_ready; /* The APN check below logs them */
    if (s_bearer_ready && !log_bearer_details_apn(primary)) {
        details_logged = false;
        /* The modem attaches by itself at power-on with the APN it last stored, before this sets the
         * new one: after a SIM swap the data connection can be up on the old operator's APN. BSNL
         * then gave an address on airteliot.com but NETOPEN failed twice (BIHAR 23:45, 2026-11-08,
         * 72 s). Attach again on the right APN before sending. */
        storage_log_debug("APN", "Data on another APN: re-attach on SIM's APN");
        s_bearer_ready = reattach_on_apn(primary) && activate_apn(primary);
    }
    if (!s_bearer_ready && primary[0]) {
        storage_log_debug("APN", "Fresh attach on the same APN");
        s_bearer_ready = reattach_on_apn(primary) && activate_apn(primary);
    }

    for (size_t i = 0; fallback_apns[i] && !s_bearer_ready; i++) {
        if (strcmp(fallback_apns[i], primary) == 0 || (xTaskGetTickCount() - start) > BEARER_SEARCH_MAX_TICKS) {
            continue;
        }
        s_bearer_ready = reattach_on_apn(fallback_apns[i]) && activate_apn(fallback_apns[i]);
    }

    if (!s_bearer_ready && primary[0]) {
        storage_log_debug("APN", "All APNs failed: resetting with AT+CGATT");
        reattach_on_apn(primary);
        ask("AT+CGATT=0\r\n", "OK", 5000);
        delay_ms(1000);
        ask("AT+CGATT=1\r\n", "OK", 5000);
        delay_ms(2000);
        s_bearer_ready = activate_apn(primary);
    }

    if (!details_logged || !s_bearer_ready) {
        log_bearer_details();
    }
}

/* "+IPD" only says a reply has started. Collect the rest, up to 8s as the ESP32 does, because a
 * "Rejected" in the body can arrive after the "200 OK" in the header. */
#define HTTP_REPLY_MAX_MS   8000
#define HTTP_REPLY_QUIET_MS 1500

static void collect_http_reply(char *buf, size_t size)
{
    size_t start = strlen(buf);
    size_t len = start;
    uint32_t quiet_ms = 0;

    for (uint32_t elapsed = 0; elapsed < HTTP_REPLY_MAX_MS; elapsed += 20) {
        bool got_data = false;
        while (s_rx_tail != s_rx_head) {
            char c = s_rx_buf[s_rx_tail];
            s_rx_tail = (s_rx_tail + 1) % RX_BUFFER_SIZE;
            got_data = true;
            if (len < size - 1) {
                buf[len++] = c;
            }
        }
        buf[len] = '\0';

        if (strstr(buf, "+IPCLOSE")) {
            break; /* Server has finished and closed the connection */
        }
        quiet_ms = got_data ? 0 : quiet_ms + 20;
        if (quiet_ms >= HTTP_REPLY_QUIET_MS && strstr(buf, "HTTP/1.")) {
            break;
        }
        delay_ms(20);
    }

    if (len > start) {
        storage_log_debug("MODEM_RX", &buf[start]);
    }
}

/* Direct TCP socket. *got_reply says the server answered, so its verdict stands. */
/* The request went out and no answer came back, so the server may well have it. It's not counted
 * as delivered, but it waits for the next slot rather than going straight out again. */
static bool s_post_unanswered = false;
static bool s_post_rejected = false;
static bool s_post_answered = false;   /* The last single send got any HTTP answer, whatever it said */

bool sim7600_post_rejected(void)
{
    return s_post_rejected;
}

/* Checks the network is still there before spending more battery on it */
bool sim7600_still_registered(void)
{
    static const char *const cmds[] = { "AT+CEREG?\r\n", "AT+CGREG?\r\n", "AT+CREG?\r\n" };
    static const char *const keys[] = { "+CEREG: ", "+CGREG: ", "+CREG: " };
    char capture[64];
    for (int i = 0; i < 3; i++) {
        clear_rx();
        send_raw(cmds[i]);
        if (wait_response(keys[i], 800, capture, sizeof(capture)) &&
            (strstr(capture, ",1") || strstr(capture, ",5"))) {
            return true;
        }
    }
    return false;
}

bool sim7600_post_unanswered(void)
{
    return s_post_unanswered;
}

/* WEB_PAGE_BEGIN */
/* 7.06: a web page where the server's short answer should be (the operator's "recharge your SIM", a
 * proxy's own page): "200 OK", but the record did not arrive. KSNDMC only: every answer seen
 * from it says Success (761 of 761 in unit 1922's logs), so a page counts as delivered only with that
 * word. The Bihar server's answers have not been seen: a page from it still counts as delivered. */
static bool reply_is_web_page(const char *r, const char *host)
{
    return strstr(host, "ksndmc.net") && (strstr(r, "<html") || strstr(r, "<HTML") || strstr(r, "<!")) &&
           !strstr(r, "Success") && !strstr(r, "SUCCESS");
}
/* WEB_PAGE_END */

/* 7.07: before data is handed to the modem on 2G. Its transmit bursts (0.58 ms, every 4.6 ms) disturb the serial
 * line to it: two office requests of 1961 reached the server with stretches of damaged characters in that very
 * rhythm (19 Dec 2026). A record has no check on this way. A new connection has just transmitted; after a pause
 * the radio is quiet until there is data to send. Not on 4G (never seen there); an unknown network counts as 2G. */
#define RADIO_QUIET_MS  2000
static void radio_quiet(void)
{
    if (s_net_mode != NET_4G) {
        delay_ms(RADIO_QUIET_MS);
    }
}

/* CHECKED_SEND_BEGIN */
/* 7.07: a record is read back from the modem before it goes out. The serial line to the modem has no check, and on 2G
 * its transmit bursts damaged characters on it (1961, 19 Dec 2026). AT+CIPSEND with no length: the modem repeats what
 * it was given (ATE1) and holds it; Ctrl+Z sends it, ESC throws it away (tried on 1961, 21 Dec 2026: 26 of 26).
 * Nothing here may hold a record back for good: a modem that repeats nothing, or repeats it changed in the same way
 * twice (its manner, not damage), is sent to in the ordinary way. Real damage differs each time: after two whole
 * tries the request goes in short pieces, which fit between two bursts. Costs about 0.1 s a record. */
#define CHECK_PIECE         20      /* Characters: 1.7 ms; the line is clean for 4 ms between two bursts */
#define CHECK_PIECE_TRIES   8
enum { GIVE_SAME, GIVE_DIFFERS, GIVE_NO_PROMPT, GIVE_LOST };
enum { CHECKED_SENT, CHECKED_ORDINARY, CHECKED_FAILED };
static bool s_echo_useless = false;     /* This modem's answers cannot be compared: until the power goes off */
static bool s_wire_damaged = false;     /* This record was seen damaged and could not be sent */

/* In what came since clear_rx(), which is left where it is */
static bool __attribute__((noinline)) rx_holds(const char *what)
{
    const uint16_t have = s_rx_head, n = (uint16_t)strlen(what);
    for (uint16_t i = 0; i + n <= have; i++) {
        if (memcmp(&s_rx_buf[i], what, n) == 0) {
            return true;
        }
    }
    return false;
}

/* GIVE_SAME: the modem holds exactly this. GIVE_DIFFERS: it held something else, thrown away. */
static int __attribute__((noinline)) give_piece(const char *data, uint16_t len, uint32_t *echo)
{
    bool cut, gone = false;
    *echo = 0;
    clear_rx();
    send_raw("AT+CIPSEND=0,\r");      /* No line feed: it could be taken as the first character of the data */
    if (!wait_response(">", 5000, NULL, 0)) {
        send_raw("\x1b\r\n");      /* If only the '>' was damaged, the modem waits for data */
        delay_ms(200);
        return GIVE_NO_PROMPT;
    }
    clear_rx();
    UART_Send(UART_MODEM, (uint8_t *)data, len, BLOCKING);
    for (int ms = 0; s_rx_head < len && ms < 300; ms += 10) {
        delay_ms(10);
    }
    if (s_rx_head == len && memcmp(s_rx_buf, data, len) == 0) {
        return GIVE_SAME;
    }
    delay_ms(200);
    for (uint16_t i = 0; i < s_rx_head; i++) {
        *echo = *echo * 33 + (uint8_t)s_rx_buf[i] + 1;
    }
    /* A ':' that lost a bit is a Ctrl+Z or an ESC: the modem took it as the end */
    cut = rx_holds("\nOK") || rx_holds("\nERROR") || rx_holds("+CIPSEND:");
    for (int i = 0; i < 3 && !gone; i++) {
        clear_rx();
        send_raw("\x1b");
        gone = wait_response("ERROR", 1000, NULL, 0);
    }
    return (gone && !cut) ? GIVE_DIFFERS : GIVE_LOST;
}

static void __attribute__((noinline)) send_held(void)
{
    s_wire_damaged = false;
    s_post_unanswered = true;
    for (int i = 0; i < 2; i++) {       /* Again if nothing came of it: the Ctrl+Z itself was damaged */
        clear_rx();
        send_raw("\x1a");
        for (int ms = 0; ms < 3000; ms += 10) {
            if (rx_holds("\nOK") || rx_holds("+CIPSEND:") || rx_holds("+IP") || rx_holds("ERROR")) {
                return;
            }
            delay_ms(10);
        }
    }
}

/* A part of a request that went out before a failure is no record: the server never gets its Content-Length */
static int __attribute__((noinline)) send_checked(const char *req, uint16_t len)
{
    uint32_t echo[2];
    bool damaged = false;
    int r = GIVE_NO_PROMPT;

    clear_rx();
    send_raw("ATE1\r\n");
    wait_response("OK", 1000, NULL, 0);     /* Not taken: nothing is repeated, seen below */
    storage_log_debug("MODEM_TX", req);
    for (int i = 0; i < 2; i++) {
        r = give_piece(req, len, &echo[i]);
        if (r == GIVE_SAME) {
            send_held();
            return CHECKED_SENT;
        }
        if (r == GIVE_NO_PROMPT) {          /* Refused, or the command itself was damaged */
            continue;
        }
        if (r == GIVE_LOST) {
            goto failed;
        }
        damaged = true;
        if (echo[i] == 0 || (i == 1 && echo[0] == echo[1])) {
            storage_log_debug("TCP", "Modem's echo can't be compared: sent unchecked");
            s_echo_useless = true;
            return CHECKED_ORDINARY;
        }
        storage_log_debug("ERROR", "Record damaged on the way to the modem: not sent, given again");
        delay_ms(500);
    }
    if (!damaged) {
        return CHECKED_ORDINARY;
    }
    for (uint16_t at = 0; at < len; at += CHECK_PIECE) {
        const bool last = at + CHECK_PIECE >= len;
        for (int i = 0; i < CHECK_PIECE_TRIES; i++) {
            r = give_piece(req + at, last ? (uint16_t)(len - at) : CHECK_PIECE, &echo[0]);
            if (r == GIVE_SAME || r == GIVE_LOST) {
                break;
            }
        }
        if (r != GIVE_SAME) {
            goto failed;
        }
        if (last) {
            send_held();
            return CHECKED_SENT;
        }
        clear_rx();
        send_raw("\x1a");
        if (!wait_response("+CIPSEND:", 5000, NULL, 0)) {
            goto failed;
        }
    }
failed:
    storage_log_debug("ERROR", "Record not given to the modem undamaged: kept");
    s_wire_damaged = true;
    return CHECKED_FAILED;
}

static void __attribute__((noinline)) echo_off(void)
{
    s_log_quiet = true;
    for (int i = 0; i < 3; i++) {
        clear_rx();
        send_raw("ATE0\r\n");
        if (wait_response("OK", 500, NULL, 0)) {
            break;
        }
    }
    s_log_quiet = false;
}
/* CHECKED_SEND_END */

static bool __attribute__((noinline)) http_post_tcp(const http_endpoint_t *endpoint, const char *host, const char *payload, char *date_hdr_out, size_t date_hdr_size, bool *got_reply)
{
    char log_msg[128];
    char capture[256] = "";

    /* Step 1: Ensure IP Stack (NETOPEN) is active */
    bool net_is_open = false;
    clear_rx();
    send_raw("AT+NETOPEN?\r\n");
    if (wait_response("+NETOPEN:", 2000, capture, sizeof(capture))) {
        if (strstr(capture, "+NETOPEN: 1")) {
            net_is_open = true;
            storage_log_debug("TCP", "NETOPEN already open (+NETOPEN: 1)");
        }
    }

    if (!net_is_open) {
        /* Only accepted while the network is closed */
        ask("AT+CIPMODE=0\r\n", "OK", 1000);

        clear_rx();
        send_raw("AT+NETOPEN\r\n");
        /* SIM7600 responds OK immediately, then asynchronously +NETOPEN: 0 on bearer activation */
        if (wait_response("+NETOPEN: 0", 20000, capture, sizeof(capture)) ||
            strstr(capture, "already opened")) {
            storage_log_debug("TCP", "NETOPEN successful (+NETOPEN: 0)");
            net_is_open = true;
        } else {
            snprintf(log_msg, sizeof(log_msg), "NETOPEN failed! (Response: %.60s)", capture);
            storage_log_debug("TCP", log_msg);
            return false;
        }
    }

    /* Step 2: Query IP address for verification */
    clear_rx();
    send_raw("AT+IPADDR\r\n");
    if (wait_response("+IPADDR:", 3000, capture, sizeof(capture))) {
        char *p = strstr(capture, "+IPADDR: ");
        if (p) {
            char ip_str[32] = "";
            text_scan(p, "+IPADDR: %31s", ip_str);
            snprintf(log_msg, sizeof(log_msg), "Assigned IP: %s", ip_str);
            storage_log_debug("TCP", log_msg);
            /* No usable IP means a dead data connection: restart it on the next attempt */
            if (ip_str[0] == '\0' || strstr(ip_str, "0.0.0.0")) {
                storage_log_debug("TCP", "No valid IP on data connection, closing network");
                send_raw("AT+NETCLOSE\r\n");
                wait_response("OK", 2000, NULL, 0);
                return false;
            }
            strncpy(s_modem_status.ip_addr, ip_str, sizeof(s_modem_status.ip_addr) - 1);
        }
    }

    /* Step 3: Close any stale socket 0 connection */
    close_socket_quiet(1000);
    delay_ms(100);

    /* Step 4: Open Layer-4 direct TCP socket to endpoint */
    char open_cmd[128];
    snprintf(open_cmd, sizeof(open_cmd), "AT+CIPOPEN=0,\"TCP\",\"%s\",%d\r\n", host, endpoint->port);
    snprintf(log_msg, sizeof(log_msg), "Connecting to %s:%d...", host, endpoint->port);
    storage_log_debug("TCP", log_msg);

    clear_rx();
    send_raw(open_cmd);
    if (!wait_response("+CIPOPEN: 0,0", 20000, capture, sizeof(capture))) {
        snprintf(log_msg, sizeof(log_msg), "CIPOPEN failed! (Response: %.60s)", capture);
        storage_log_debug("TCP", log_msg);
        if (!strstr(capture, "+CIPOPEN:")) {
            /* No answer at all: socket 0 is still opening and AT+CIPCLOSE doesn't stop that, so the
             * next try got "+CIPOPEN: 0,4 ERROR" at once (BIHAR 07:00, 2026-11-09). Closing the
             * network clears it; the next try opens it again. */
            ask("AT+NETCLOSE\r\n", "+NETCLOSE", 3000);
        }
        return false;
    }
    storage_log_debug("TCP", "TCP socket connected (+CIPOPEN: 0,0 OK)!");

    delay_ms(150);
    radio_quiet();

    /* Step 5: Format HTTP Request Headers */
    const char *content_type = (endpoint->format == FORMAT_JSON) ? "application/json" : "application/x-www-form-urlencoded";
    /* Host is what we connected to, as in the TWS6 firmware that delivers on this board */
    char port_text[8] = "";
    if (endpoint->port != 80) {
        snprintf(port_text, sizeof(port_text), ":%d", endpoint->port);
    }
    int req_len = snprintf(s_http_req, sizeof(s_http_req),
        "POST %s HTTP/1.1\r\n"
        "Host: %s%s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        endpoint->path, host, port_text, content_type, (int)strlen(payload), payload
    );

    /* Step 6: Send Data */
    const bool checked = s_net_mode != NET_4G && !s_echo_useless && req_len < (int)sizeof(s_http_req);
    int given = checked ? send_checked(s_http_req, (uint16_t)req_len) : CHECKED_ORDINARY;
    if (given == CHECKED_FAILED) {
        close_socket_quiet(1000);
        echo_off();
        return false;
    }
    if (given == CHECKED_ORDINARY) {
        char send_cmd[32];
        if (checked) {
            echo_off();     /* Or the request itself is read back as part of the server's answer */
        }
        snprintf(send_cmd, sizeof(send_cmd), "AT+CIPSEND=0,%d\r\n", req_len);
        if (!ask(send_cmd, ">", 5000)) {
            storage_log_debug("TCP", "CIPSEND failed: No '>' prompt!");
            close_socket_quiet(0);
            return false;
        }
        s_echo_useless = true;      /* This way works and the other did not: no more tries until the power goes off */

        storage_log_debug("TCP", "Streaming HTTP payload...");
        clear_rx();
        s_post_unanswered = true;
        send_raw(s_http_req);
    }

    /* Step 7: Wait for Server Response */
    bool success = false;
    s_http_capture[0] = '\0';
    /* "+IP" catches +IPD and +IPCLOSE: a closed socket can't answer, so stop waiting */
    if (wait_response("+IP", 15000, s_http_capture, sizeof(s_http_capture)) && !strstr(s_http_capture, "+IPD")) {
        storage_log_debug("HTTP", "Connection closed with no reply from the server");
    } else if (strstr(s_http_capture, "+IPD")) {
        storage_log_debug("TCP", "Received server response (+IPD)");
        *got_reply = true;
        s_post_unanswered = false;
        collect_http_reply(s_http_capture, sizeof(s_http_capture));
        storage_log_http(s_http_capture);

        /* Parse and log HTTP status line or first line of response */
        char resp_line[128] = "";
        char *http_ver = strstr(s_http_capture, "HTTP/1.");
        if (http_ver) {
            char *eol = strstr(http_ver, "\r\n");
            size_t slen = eol ? (size_t)(eol - http_ver) : 32;
            if (slen >= sizeof(resp_line)) slen = sizeof(resp_line) - 1;
            strncpy(resp_line, http_ver, slen);
            resp_line[slen] = '\0';
        } else {
            snprintf(resp_line, sizeof(resp_line), "%.60s", s_http_capture);
        }
        char log_resp[160];
        snprintf(log_resp, sizeof(log_resp), "Server Status: %s", resp_line);
        storage_log_debug("HTTP", log_resp);

        /* These servers can answer HTTP 200 with "Rejected" in the body: that is not delivered */
        if (strstr(s_http_capture, "Rejected") ||
            strstr(s_http_capture, "rejected") ||
            strstr(s_http_capture, "REJECTED") ||
            strstr(s_http_capture, "Invalid") ||
            strstr(s_http_capture, "invalid")) {
            s_post_rejected = true;
            storage_log_debug("HTTP", "Server REJECTED the record");
            sync_clock_from_server(s_http_capture, true);
        } else if (reply_is_web_page(s_http_capture, endpoint->domain)) {
            storage_log_debug("ERROR", "Web page instead of the server's answer: not delivered");
        } else if (strstr(s_http_capture, "200 OK") ||
            strstr(s_http_capture, "Success") ||
            strstr(s_http_capture, "SUCCESS") ||
            strstr(s_http_capture, "accepted") ||
            strstr(s_http_capture, "ACCEPTED")) {
            success = true;
            storage_log_debug("HTTP", "HTTP POST Verified OK (200 / Success)");
            sync_clock_from_server(s_http_capture, false);

            /* Extract server Date: header if present to update RTC */
            char *d_ptr = strstr(s_http_capture, "Date: ");
            if (d_ptr && date_hdr_out && date_hdr_size > 0) {
                char *end = strstr(d_ptr, "\r\n");
                if (end) {
                    size_t len = end - d_ptr;
                    if (len >= date_hdr_size) len = date_hdr_size - 1;
                    strncpy(date_hdr_out, d_ptr, len);
                    date_hdr_out[len] = '\0';
                }
            }
        } else {
            storage_log_debug("HTTP", "Server response rejected (no 200 OK / Success matched)");
        }
    } else {
        storage_log_debug("HTTP", "HTTP Response timeout (no +IPD received within 15s)!");
    }

    /* Step 8: Close TCP socket */
    close_socket_quiet(1000);
    if (checked) {
        echo_off();
    }

    return success;
}

/* The modem's own HTTP commands: the ESP32's fallback when a TCP post gets no answer */
/* The modem's HTTP commands give only the body unless asked for the headers, where Date is */
static void sync_clock_after_modem_http(bool rejected)
{
    char ts[16];
    if (!intermcu_parse_server_time(s_http_capture, ts, sizeof(ts))) {
        s_http_capture[0] = '\0';
        clear_rx();
        send_raw("AT+HTTPHEAD\r\n");
        wait_response("+HTTPHEAD:", 3000, s_http_capture, sizeof(s_http_capture));
    }
    sync_clock_from_server(s_http_capture, rejected);
}

static bool __attribute__((noinline)) http_post_modem_stack(const http_endpoint_t *endpoint, const char *payload)
{
    const char *content_type = (endpoint->format == FORMAT_JSON) ? "application/json" : "application/x-www-form-urlencoded";
    char log_msg[96];
    bool success = false;

    if (s_wire_damaged) {
        return false;       /* This way has no check */
    }
    storage_log_debug("HTTP", "TCP post unconfirmed, trying modem HTTP commands");

    /* A session left open makes HTTPINIT fail */
    ask("AT+HTTPTERM\r\n", "OK", 1000);
    radio_quiet();      /* The other ways were tried just before; nothing transmits from here to HTTPACTION */

    if (!ask("AT+HTTPINIT\r\n", "OK", 5000)) {
        storage_log_debug("HTTP", "AT+HTTPINIT failed");
        return false;
    }

    if (endpoint->port == 80) {
        snprintf(s_http_req, sizeof(s_http_req), "AT+HTTPPARA=\"URL\",\"http://%s%s\"\r\n", endpoint->domain, endpoint->path);
    } else {
        snprintf(s_http_req, sizeof(s_http_req), "AT+HTTPPARA=\"URL\",\"http://%s:%d%s\"\r\n", endpoint->domain, endpoint->port, endpoint->path);
    }
    ask(s_http_req, "OK", 1000);

    snprintf(s_http_req, sizeof(s_http_req), "AT+HTTPPARA=\"CONTENT\",\"%s\"\r\n", content_type);
    ask(s_http_req, "OK", 1000);

    ask("AT+HTTPPARA=\"ACCEPT\",\"*/*\"\r\n", "OK", 1000);

    snprintf(s_http_req, sizeof(s_http_req), "AT+HTTPDATA=%d,5000\r\n", (int)strlen(payload));
    if (!ask(s_http_req, "DOWNLOAD", 5000)) {
        storage_log_debug("HTTP", "AT+HTTPDATA: no DOWNLOAD prompt");
        goto done;
    }

    if (!ask(payload, "OK", 6000)) {
        storage_log_debug("HTTP", "AT+HTTPDATA: payload not confirmed");
        goto done;
    }

    clear_rx();
    s_post_unanswered = true;
    send_raw("AT+HTTPACTION=1\r\n");
    if (!wait_response("+HTTPACTION:", 25000, s_http_capture, sizeof(s_http_capture))) {
        storage_log_debug("HTTP", "AT+HTTPACTION: no result in 25s");
        goto done;
    }

    /* +HTTPACTION: 1,<status>,<length> */
    int status = 0;
    int length = 0;
    const char *field = strstr(s_http_capture, "+HTTPACTION:");
    field = field ? strchr(field, ',') : NULL;
    if (field) {
        status = atoi(field + 1);
        field = strchr(field + 1, ',');
        length = field ? atoi(field + 1) : 0;
    }
    snprintf(log_msg, sizeof(log_msg), "Modem HTTP status %d, body %d bytes", status, length);
    storage_log_debug("HTTP", log_msg);
    /* 6xx and 7xx are the modem's own errors, not the server's answer */
    if (status >= 100 && status <= 599) {
        s_post_unanswered = false;
        s_post_answered = true;     /* 7.02: the server answered (sim7600_post_answered) */
    }
    if (status < 200 || status > 202) {
        goto done;
    }

    s_http_capture[0] = '\0';
    if (length > 0) {
        clear_rx();
        send_raw("AT+HTTPREAD=0,512\r\n");
        if (!wait_response("+HTTPREAD:", 10000, s_http_capture, sizeof(s_http_capture))) {
            /* 7.07: the answer could not be read: it may be a refusal, so it is not taken as delivered */
            storage_log_debug("ERROR", "Server's answer could not be read: record kept");
            s_post_answered = false;
            s_post_unanswered = true;
            goto done;
        }
    }
    storage_log_http(s_http_capture);

    if (strstr(s_http_capture, "Rejected") || strstr(s_http_capture, "rejected") ||
        strstr(s_http_capture, "REJECTED") || strstr(s_http_capture, "Invalid") ||
        strstr(s_http_capture, "invalid")) {
        s_post_rejected = true;
            storage_log_debug("HTTP", "Server REJECTED the record");
        sync_clock_after_modem_http(true);
    } else if (reply_is_web_page(s_http_capture, endpoint->domain)) {
        storage_log_debug("ERROR", "Web page instead of the server's answer: not delivered");
    } else {
        success = true;
        storage_log_debug("HTTP", "HTTP POST Verified OK through modem HTTP commands");
        sync_clock_after_modem_http(false);
    }

done:
    ask("AT+HTTPTERM\r\n", "OK", 2000);
    return success;
}

/* The name comes first, so a server can move to a new IP with no firmware change. The IP is there
 * for when the name can't be looked up. */
const char *sim7600_route_name(int route)
{
    switch (route) {
    case 0:  return "NAME";
    case 1:  return "IP";
    default: return "MODEM_HTTP";
    }
}

static bool post_by_route(const http_endpoint_t *endpoint, const char *payload, int route,
                          char *date_hdr_out, size_t date_hdr_size, bool *got_reply)
{
    char msg[64];
    bool ok;
    snprintf(msg, sizeof(msg), "Sending by %s (%s)", sim7600_route_name(route),
             (route == 1) ? endpoint->ip : endpoint->domain);
    storage_log_debug("HTTP", msg);

    if (route == 0) {
        ok = http_post_tcp(endpoint, endpoint->domain, payload, date_hdr_out, date_hdr_size, got_reply);
    } else if (route == 1) {
        ok = http_post_tcp(endpoint, endpoint->ip, payload, date_hdr_out, date_hdr_size, got_reply);
    } else {
        ok = http_post_modem_stack(endpoint, payload);
    }
    snprintf(msg, sizeof(msg), "%s by %s", ok ? "Delivered" : "Not delivered", sim7600_route_name(route));
    storage_log_debug("HTTP", msg);
    return ok;
}

/* One send by one route: the caller decides how many it gets */
bool sim7600_http_post_once(const http_endpoint_t *endpoint, const char *payload, int route)
{
    if (!endpoint || !payload) return false;

    ensure_bearer();

    bool got_reply = false;
    s_post_unanswered = false;
    s_post_rejected = false;
    s_post_answered = false;
    if (route == 0) {
        s_wire_damaged = false;
    }
    bool ok = post_by_route(endpoint, payload, route, NULL, 0, &got_reply);
    s_post_answered = s_post_answered || got_reply;
    return ok;
}

bool sim7600_post_answered(void)
{
    return s_post_answered;
}

/* ---- GET from our own server (firmware over the air) ----
 * Socket 0 stays open between calls, so a file comes in many small pieces without a new connection
 * for each. The receive mode is left as the data posts use it. The reply is put together in
 * s_rx_temp from the modem's "+IPD<n>" blocks; only text is expected (a .hex file, short answers). */
static bool s_get_open = false;

void sim7600_http_get_close(void)
{
    if (s_get_open) {
        s_get_open = false;
        clear_rx();
        close_socket_quiet(1000);
    }
}

/* Takes the reply off the UART. Returns the HTTP bytes collected (headers and body), 0 if none. */
static size_t __attribute__((noinline)) get_collect(uint32_t timeout_ms, int *status, int *body_at)
{
    char line[40];
    size_t line_len = 0, have = 0;
    uint32_t block_left = 0;
    long content_len = -1;
    bool closed = false;

    *body_at = -1;
    for (uint32_t elapsed = 0; elapsed < timeout_ms; elapsed += 10) {
        while (s_rx_tail != s_rx_head) {
            const char c = s_rx_buf[s_rx_tail];
            s_rx_tail = (uint16_t)((s_rx_tail + 1) % RX_BUFFER_SIZE);
            if (block_left > 0) {
                block_left--;
                if (have < sizeof(s_rx_temp) - 1) {
                    s_rx_temp[have++] = c;
                }
            } else if (c == '\n') {
                line[line_len] = '\0';
                line_len = 0;
                if (strncmp(line, "+IPD", 4) == 0) {
                    block_left = (uint32_t)atoi(line + 4);
                } else if (strncmp(line, "+IPCLOSE", 8) == 0 || strncmp(line, "+CIPCLOSE", 9) == 0) {
                    closed = true;
                } else if (strncmp(line, "+CMTI", 5) == 0) {
                    note_sms_arrival();
                }
            } else if (c != '\r' && line_len < sizeof(line) - 1) {
                line[line_len++] = c;
            }
        }
        s_rx_temp[have] = '\0';
        if (*body_at < 0) {
            const char *end = strstr(s_rx_temp, "\r\n\r\n");
            if (end) {
                const char *cl = strstr(s_rx_temp, "Content-Length: ");
                *body_at = (int)(end + 4 - s_rx_temp);
                *status = (strncmp(s_rx_temp, "HTTP/1.", 7) == 0) ? atoi(s_rx_temp + 9) : 0;
                content_len = (cl && cl < end) ? atol(cl + 16) : -1;
                if (content_len < 0) {
                    return 0;   /* Our server always gives the length */
                }
            }
        }
        if (*body_at >= 0 && block_left == 0 && (long)(have - (size_t)*body_at) >= content_len) {
            if (closed) {
                s_get_open = false;
            }
            return (size_t)*body_at + (size_t)content_len;
        }
        if (closed && block_left == 0) {
            s_get_open = false;
            return 0;
        }
        delay_ms(10);
    }
    return 0;
}

/* Why the last sim7600_http_get() failed, for the log (its modem replies are not logged: a download
 * is hundreds of requests). v6.9.57: a check on 1922 failed in under a second with nothing to show why. */
static char s_get_fail[88];

const char *sim7600_http_get_fail_text(void)
{
    return s_get_fail;
}

/* The step, then what the modem said (wait_response leaves it in s_rx_temp, on an error or a timeout) */
static void get_fail_note(const char *step)
{
    size_t n = (size_t)snprintf(s_get_fail, sizeof(s_get_fail), "%s: ", step);
    bool space = true;
    for (const char *p = s_rx_temp; *p && n < sizeof(s_get_fail) - 1; p++) {
        const bool blank = (*p == '\r' || *p == '\n' || *p == ' ');
        if (blank ? !space : (*p > ' ' && *p < 127)) {
            s_get_fail[n++] = blank ? ' ' : *p;
            space = blank;
        }
    }
    if (n == strlen(step) + 2) {
        n += (size_t)snprintf(s_get_fail + n, sizeof(s_get_fail) - n, "no answer");
    }
    s_get_fail[n < sizeof(s_get_fail) ? n : sizeof(s_get_fail) - 1] = '\0';
}

static bool s_get_once = false;
void sim7600_http_get_once(bool once)
{
    s_get_once = once;
}

#define GET_DROPPED_MS  5000    /* No answer this soon is a dropped connection, not a slow link */

const char *sim7600_http_get(const char *host, uint16_t port, const char *path, int *len, int *status)
{
    char cmd[80];
    *len = 0;
    *status = 0;
    s_get_fail[0] = '\0';
    s_log_quiet = true;
    int tries = s_get_once ? 1 : 3;
    /* 7.07: SEND STATUS comes here with the data connection not switched on yet (a slot's record post does that
     * first): its first try always failed, after 25 s (1961, 19 Dec 2026) */
    if (!s_bearer_ready && s_active_apn[0]) {
        s_bearer_ready = activate_apn(s_active_apn);
        s_log_quiet = true;
    }
    for (int attempt = 0; attempt < tries; attempt++) {
        const bool new_connection = !s_get_open;
        if (!s_get_open) {
            clear_rx();
            send_raw("AT+NETOPEN?\r\n");
            if (!wait_response("+NETOPEN: 1", 2000, NULL, 0)) {
                clear_rx();
                send_raw("AT+NETOPEN\r\n");
                if (!wait_response("+NETOPEN: 0", 20000, NULL, 0)) {
                    get_fail_note("NETOPEN");
                }
            }
            close_socket_quiet(1000);
            s_log_quiet = true;
            snprintf(cmd, sizeof(cmd), "AT+CIPOPEN=0,\"TCP\",\"%.40s\",%u\r\n", host, (unsigned)port);
            clear_rx();
            send_raw(cmd);
            if (!wait_response("+CIPOPEN: 0,0", 20000, NULL, 0)) {
                get_fail_note("CIPOPEN");
                /* v6.9.57: socket 0 still closing after the data post (1922 on 2G, 17 Nov 14:46) is
                 * refused at once ("+CIPOPEN: 0,4 ERROR"); this gave up there. Closing the network
                 * clears it, as for the post (BIHAR, 9 Nov); the next attempt opens it again. */
                clear_rx();
                send_raw("AT+NETCLOSE\r\n");
                wait_response("+NETCLOSE", 3000, NULL, 0);
                s_log_quiet = true;
                delay_ms(1000);
                continue;
            }
            s_get_open = true;
        }
        if (new_connection || s_get_once) {     /* Not between a file's pieces: hundreds, each with its own check */
            radio_quiet();
        }
        const int req_len = snprintf(s_http_req, sizeof(s_http_req), "GET %s HTTP/1.1\r\nHost: %.40s\r\nUser-Agent: aio9\r\n\r\n",
                                     path, host);    /* 7.07: the same request as the ESP32 units' */
        snprintf(cmd, sizeof(cmd), "AT+CIPSEND=0,%d\r\n", req_len);
        clear_rx();
        send_raw(cmd);
        if (wait_response(">", 5000, NULL, 0)) {
            int body_at = -1;
            clear_rx();
            send_raw(s_http_req);
            const portTickType asked_at = xTaskGetTickCount();
            const size_t total = get_collect(15000, status, &body_at);
            /* 7.07 (1961, 19 Dec 2026): the request reached the office damaged (400), or the connection was dropped at
             * once with no answer: asked once more on a new connection, also where one try is the rule */
            const bool damaged = (total > 0 && *status == 400);
            if (attempt == 0 && (damaged || (total == 0 && (xTaskGetTickCount() - asked_at) < GET_DROPPED_MS / portTICK_RATE_MS))) {
                tries = s_get_once ? 2 : 3;
            }
            if (total > 0 && !(damaged && attempt == 0)) {
                s_rx_temp[total] = '\0';
                s_get_fail[0] = '\0';
                *len = (int)(total - (size_t)body_at);
                s_log_quiet = false;
                return &s_rx_temp[body_at];
            }
            snprintf(s_get_fail, sizeof(s_get_fail), "REPLY: %s, HTTP %d",
                     (body_at < 0) ? "none or cut short in 15 s" : "incomplete", *status);
        } else {
            get_fail_note("CIPSEND");
        }
        /* The server ends a kept connection after a while: one more try on a new one */
        s_get_open = true;
        sim7600_http_get_close();
        s_log_quiet = true;
    }
    s_log_quiet = false;
    return NULL;
}

bool sim7600_http_post(const http_endpoint_t *endpoint, const char *payload, char *date_hdr_out, size_t date_hdr_size)
{
    if (!endpoint || !payload) return false;

    ensure_bearer();

    bool got_reply = false;
    s_post_unanswered = false;
    s_post_rejected = false;
    /* If the server answered "no", asking again another way won't change that, and if it may have
     * the record, the next slot sends it. */
    bool success = false;
    for (int route = 0; route < 3 && !success && !got_reply && !s_post_unanswered; route++) {
        if (route > 0) {
            delay_ms(1000);
        }
        success = post_by_route(endpoint, payload, route, date_hdr_out, date_hdr_size, &got_reply);
    }

    if (!success && !got_reply) {
        log_bearer_details();
    }
    return success;
}

#if ENABLE_TEST_SEND
/* TEMPORARY: runs after a failed TEST SEND to show which layer drops the data. The GETs store
 * nothing. Every result is in the log under [DIAG]. */
static void diag_query(const char *cmd)
{
    ask(cmd, "OK", 2000);
}

/* A socket can linger after its reply: restart the network so each check starts clean */
static void diag_restart_network(void)
{
    ask("AT+NETCLOSE\r\n", "+NETCLOSE", 5000);
    delay_ms(500);
    ask("AT+NETOPEN\r\n", "+NETOPEN: 0", 10000);
}

static void __attribute__((noinline)) diag_get(const char *host, int port, const char *path)
{
    char line[112];
    int len = snprintf(s_http_req, sizeof(s_http_req), "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", path, host);
    const char *result = "COULD NOT CONNECT";

    clear_rx();
    close_socket_quiet(1000);

    snprintf(line, sizeof(line), "AT+CIPOPEN=0,\"TCP\",\"%s\",%d\r\n", host, port);
    if (ask(line, "+CIPOPEN: 0,0", 20000)) {
        snprintf(line, sizeof(line), "AT+CIPSEND=0,%d\r\n", len);
        clear_rx();
        send_raw(line);
        result = "NO SEND PROMPT";
        if (wait_response(">", 5000, NULL, 0)) {
            s_http_capture[0] = '\0';
            clear_rx();
            send_raw(s_http_req);
            result = "NO RESPONSE IN 15S";
            if (wait_response("+IP", 15000, s_http_capture, sizeof(s_http_capture))) {
                if (strstr(s_http_capture, "+IPD")) {
                    collect_http_reply(s_http_capture, sizeof(s_http_capture));
                    result = "GOT A REPLY";
                } else {
                    result = "CLOSED WITH NO REPLY";
                }
            }
        }
    }
    clear_rx();
    close_socket_quiet(1000);

    snprintf(line, sizeof(line), "GET %s:%d%s -> %s", host, port, path, result);
    storage_log_debug("DIAG", line);
    diag_restart_network();
}

/* The POST with AT+CIPRXGET=1 (manual receive), the mode of the gprs_v2 flow known to work with
 * this SIM. The mode can only change while the network is closed. */
static bool __attribute__((noinline)) diag_post_rxget(const http_endpoint_t *endpoint, const char *payload)
{
    char line[80];
    bool sent = false;
    const char *result = "COULD NOT CONNECT";
    int len = snprintf(s_http_req, sizeof(s_http_req),
        "POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: %s\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n%s",
        endpoint->path, endpoint->ip,
        (endpoint->format == FORMAT_JSON) ? "application/json" : "application/x-www-form-urlencoded",
        (int)strlen(payload), payload);

    ask("AT+NETCLOSE\r\n", "+NETCLOSE", 3000);
    diag_query("AT+CIPRXGET=1\r\n");
    ask("AT+NETOPEN\r\n", "+NETOPEN: 0", 10000);

    snprintf(line, sizeof(line), "AT+CIPOPEN=0,\"TCP\",\"%s\",%d\r\n", endpoint->ip, endpoint->port);
    if (ask(line, "+CIPOPEN: 0,0", 20000)) {
        snprintf(line, sizeof(line), "AT+CIPSEND=0,%d\r\n", len);
        clear_rx();
        send_raw(line);
        result = "NO SEND PROMPT";
        if (wait_response(">", 5000, NULL, 0)) {
            s_http_capture[0] = '\0';
            clear_rx();
            send_raw(s_http_req);
            result = "NO RESPONSE IN 15S";
            /* Wait past our own send confirmation for what happens next */
            wait_response("+CIPSEND:", 5000, s_http_capture, sizeof(s_http_capture));
            if (!strstr(s_http_capture, "+CIPRXGET: 1") && !strstr(s_http_capture, "+IPCLOSE")) {
                wait_response("+", 15000, s_http_capture, sizeof(s_http_capture));
            }
            if (strstr(s_http_capture, "+CIPRXGET: 1")) {
                s_http_capture[0] = '\0';
                clear_rx();
                send_raw("AT+CIPRXGET=2,0,512\r\n");
                wait_response("OK", 5000, s_http_capture, sizeof(s_http_capture));
                storage_log_http(s_http_capture);
                result = "GOT A REPLY";
                sent = strstr(s_http_capture, "200 OK") && !strstr(s_http_capture, "Rejected") && !strstr(s_http_capture, "Invalid");
            } else if (strstr(s_http_capture, "+IPCLOSE")) {
                result = "CLOSED WITH NO REPLY";
            }
        }
    }
    clear_rx();
    close_socket_quiet(1000);
    ask("AT+NETCLOSE\r\n", "+NETCLOSE", 3000);
    diag_query("AT+CIPRXGET=0\r\n");

    snprintf(line, sizeof(line), "POST with AT+CIPRXGET=1 -> %s%s", result, sent ? ", DELIVERED" : "");
    storage_log_debug("DIAG", line);
    return sent;
}

bool sim7600_net_diagnostics(const http_endpoint_t *endpoint, const char *payload)
{
    storage_log_debug("DIAG", "=== Checks after a failed send ===");
    report_progress("RUNNING CHECKS  ");

    /* 1. Modem firmware and its stored socket settings */
    diag_query("AT+CGMR\r\n");
    diag_query("AT+CIPCCFG?\r\n");
    diag_query("AT+CIPTIMEOUT?\r\n");
    diag_query("AT+CIPSENDMODE?\r\n");
    diag_query("AT+CIPHEAD?\r\n");
    diag_query("AT+CIPRXGET?\r\n");

    /* 2. Is the data connection up, and can it reach the server at all? */
    ask("AT+NETOPEN\r\n", "+NETOPEN: 0", 10000);

    char ping[64];
    snprintf(ping, sizeof(ping), "AT+CPING=\"%s\",1,3,64,1000,10000,255\r\n", endpoint->ip);
    ask(ping, "+CPING: 3", 20000);

    /* 3. A reply from this server to a GET says the POST is what gets dropped. A reply from other
     *    sites, but not this one, points at the route to this server. The gprs_v2 flow known to
     *    work with this SIM used the test server on 8090 and Bihar on 8085, never port 80, so
     *    those two separate this firmware from the port. */
    diag_restart_network();
    diag_get(endpoint->ip, endpoint->port, endpoint->path);
    diag_get("rtdas.ksndmc.net", 80, "/tws_gprs/update_tws_data_v3");
    diag_get("example.com", 80, "/");
    diag_get("sittest5.eastus.cloudapp.azure.com", 8090, "/trg/test");
    diag_get("115.245.49.114", 8085, "/Home/UpdateTRGData"); /* The ESP32's active Bihar server */

    /* 4. The receive mode of the flow known to work with this SIM */
    if (diag_post_rxget(endpoint, payload)) {
        return true;
    }
    ask("AT+NETOPEN\r\n", "+NETOPEN: 0", 10000);

    /* 5. TWS6 never sends AT&D0, and this close code can mean DTR went off */
    bool got_reply = false;
    storage_log_debug("DIAG", "POST again with AT&D1");
    diag_query("AT&D1\r\n");
    bool sent = http_post_tcp(endpoint, endpoint->ip, payload, NULL, 0, &got_reply);
    diag_query("AT&D0\r\n");

    storage_log_debug("DIAG", sent ? "POST with AT&D1: DELIVERED" :
                               got_reply ? "POST with AT&D1: server replied, record refused" :
                               "POST with AT&D1: no reply");
    return sent;
}
#endif /* ENABLE_TEST_SEND */

/* GPS_PARSE_BEGIN */
/* One ddmm.mmmmmm or dddmm.mmmmmm coordinate to millionths of a degree, with no floats */
static bool gps_parse_coord(const char *p, char dir_pos, char dir_neg, int32_t *out)
{
    uint32_t whole = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9' && digits < 6) {
        whole = whole * 10 + (uint32_t)(*p++ - '0');
        digits++;
    }
    if (digits < 3 || *p != '.') {
        return false;
    }
    p++;

    uint32_t minute_micro = 0;
    for (int i = 0; i < 6; i++) {
        minute_micro *= 10;
        if (*p >= '0' && *p <= '9') {
            minute_micro += (uint32_t)(*p++ - '0');
        }
    }
    while (*p >= '0' && *p <= '9') {
        p++;
    }
    if (*p != ',') {
        return false;
    }
    p++;
    if (*p != dir_pos && *p != dir_neg) {
        return false;
    }

    uint32_t minutes = whole % 100;
    if (minutes >= 60) {
        return false;
    }
    int32_t value = (int32_t)((whole / 100) * 1000000UL + (minutes * 1000000UL + minute_micro) / 60UL);
    *out = (*p == dir_neg) ? -value : value;
    return true;
}

/* "+CGPSINFO: 1259.432487,N,07732.253059,E,270820,075955.0,965.2,0.0,267.7".
 * While searching it is "+CGPSINFO: ,,,,,,,,". */
static bool gps_parse_info(const char *reply, int32_t *lat, int32_t *lon)
{
    const char *p = strstr(reply, "+CGPSINFO:");
    if (!p) {
        return false;
    }
    p += 10;
    while (*p == ' ') {
        p++;
    }
    if (!gps_parse_coord(p, 'N', 'S', lat)) {
        return false;
    }
    for (int commas = 0; commas < 2; commas++) {
        p = strchr(p, ',');
        if (!p) {
            return false;
        }
        p++;
    }
    if (!gps_parse_coord(p, 'E', 'W', lon)) {
        return false;
    }
    return !(*lat == 0 && *lon == 0) && *lat >= -90000000 && *lat <= 90000000 && *lon >= -180000000 && *lon <= 180000000;
}

/* Metres between two positions. Short-range flat-earth form, plenty for a 50 m check. */
static uint32_t gps_distance_m(int32_t lat1, int32_t lon1, int32_t lat2, int32_t lon2)
{
    float x = ((float)lat1 + (float)lat2) * 0.5f * 1.745329e-8f; /* Mean latitude, radians */
    float cos_lat = 1.0f - x * x / 2.0f + x * x * x * x / 24.0f;
    float north = (float)(lat2 - lat1) * 0.1111949f;
    float east = (float)(lon2 - lon1) * 0.1111949f * cos_lat;
    float square = north * north + east * east;
    if (square >= 1.0e12f) {
        return 1000000UL; /* Far enough: no need for the root */
    }
    float root = (square > 1.0f) ? square : 1.0f;
    for (int i = 0; i < 24; i++) {
        root = (root + square / root) * 0.5f;
    }
    return (uint32_t)(root + 0.5f);
}
/* GPS_PARSE_END */

/* GPS_TIME_BEGIN */
/* The UTC date and time in a +CGPSINFO reply, written as an HTTP Date line so it goes through the
 * same GMT to IST conversion as the server's. ...,E,270820,075955.0,... */
static bool gps_time_as_date_line(const char *reply, char *out, size_t size)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *p = strstr(reply, "+CGPSINFO:");
    if (!p) {
        return false;
    }
    for (int commas = 0; commas < 4; commas++) {
        p = strchr(p, ',');
        if (!p) {
            return false;
        }
        p++;
    }
    /* ddmmyy,hhmmss */
    for (int i = 0; i < 13; i++) {
        bool ok = (i == 6) ? (p[i] == ',') : (p[i] >= '0' && p[i] <= '9');
        if (!ok) {
            return false;
        }
    }
    int month = (p[2] - '0') * 10 + (p[3] - '0');
    if (month < 1 || month > 12) {
        return false;
    }
    snprintf(out, size, "Date: %.2s %.3s 20%.2s %.2s:%.2s:%.2s GMT", p, &months[(month - 1) * 3], p + 4, p + 7, p + 9, p + 11);
    return true;
}
/* GPS_TIME_END */

/* Same rule as the server's: only a real drift moves the clock, or a clock that isn't valid */
static void __attribute__((noinline)) correct_clock_from_gps(const char *reply)
{
    char date_line[40];
    char gps_ts[16];
    char msg[72];
    telemetry_data_t t;

    if (!gps_time_as_date_line(reply, date_line, sizeof(date_line)) ||
        !intermcu_parse_server_time(date_line, gps_ts, sizeof(gps_ts))) {
        storage_log_debug("RTC", "No usable time in the GPS reply");
        return;
    }

    bool have_clock = intermcu_get_telemetry(&t);
    long drift = have_clock ? intermcu_clock_drift_sec(t.present_time, gps_ts) : -1;
    if (drift >= 0 && drift < clock_drift_limit(false)) {
        snprintf(msg, sizeof(msg), "Clock agrees with GPS, drift %lds", drift);
        storage_log_debug("RTC", msg);
        return;
    }

    snprintf(msg, sizeof(msg), "RTC corrected from GPS: %.14s -> %s (drift %lds)",
             have_clock ? t.present_time : "none", gps_ts, drift);
    storage_log_debug("RTC", msg);
    hal_power_sync_rtc(gps_ts);
    intermcu_update_time(gps_ts);
}

static void gps_turn_off(void)
{
    ask("AT+CGPS=0\r\n", "+CGPS: 0", 3000);
    clear_rx();
    send_raw("AT+CVAUXS=0\r\n"); /* Antenna supply off */
    wait_response("OK", 1000, NULL, 0);
}

gps_result_t sim7600_gps_update(const char *today)
{
    char cap[128];
    char line[96];
    int32_t lat = 0, lon = 0;

    storage_log_debug("GPS", "Search starting");
    report_progress("GPS STARTING... ");

    /* Older firmware set CGPSAUTO=1, which starts GPS at every modem power-up */
    ask("AT+CGPSAUTO=0\r\n", "OK", 1000);
    /* Supply for an active antenna, as in the TWS firmware */
    ask("AT+CVAUXV=3050\r\n", "OK", 1000);
    ask("AT+CVAUXS=1\r\n", "OK", 1000);

    cap[0] = '\0';
    clear_rx();
    send_raw("AT+CGPS?\r\n");
    wait_response("OK", 2000, cap, sizeof(cap));
    if (!strstr(cap, "+CGPS: 1")) {
        if (!ask("AT+CGPS=1\r\n", "OK", 3000)) {
            if (!ask("AT+CGPS=1,1\r\n", "OK", 3000)) {
                storage_log_debug("GPS", "Modem refused AT+CGPS");
                gps_turn_off();
                return GPS_NOT_AVAILABLE;
            }
        }
    }

    /* Two readings in a row that agree: the very first fix after a cold start can be well off */
    bool have_first = false, have_fix = false;
    int32_t first_lat = 0, first_lon = 0;
    uint32_t waited = 0;
    report_progress("GPS SEARCHING...");
    /* v6.9.63: power save during a search (keypad EN) cancels it at the next 5 s step */
    while (waited < GPS_FIX_TIMEOUT_SEC && !have_fix && !sim7600_is_cancel_requested()) {
        delay_ms(5000);
        waited += 5;
        cap[0] = '\0';
        clear_rx();
        send_raw("AT+CGPSINFO\r\n");
        if (wait_response("OK", 2000, cap, sizeof(cap)) && gps_parse_info(cap, &lat, &lon)) {
            if (have_first && gps_distance_m(first_lat, first_lon, lat, lon) <= GPS_MOVE_LIMIT_M) {
                have_fix = true;
            }
            first_lat = lat;
            first_lon = lon;
            have_first = true;
        } else {
            have_first = false;
        }
    }
    gps_turn_off();

    if (have_fix) {
        correct_clock_from_gps(cap); /* cap still holds the agreed reading */
    }

    if (!have_fix) {
        snprintf(line, sizeof(line), "No fix after %lus: GPS off", (unsigned long)waited);
        storage_log_debug("GPS", line);
        return GPS_NO_FIX;
    }

    int32_t old_lat = 0, old_lon = 0;
    bool have_old = flash_nvram_get_location(&old_lat, &old_lon);
    uint32_t moved = have_old ? gps_distance_m(old_lat, old_lon, lat, lon) : 0;

    snprintf(line, sizeof(line), "Fix after %lus: %ld,%ld (millionths of a degree), moved %lum", (unsigned long)waited,
             (long)lat, (long)lon, (unsigned long)moved);
    storage_log_debug("GPS", line);

    if (have_old && moved <= GPS_MOVE_LIMIT_M) {
        return GPS_SAME_POSITION; /* Nothing to write */
    }
    if (!flash_nvram_set_location(lat, lon, today)) {
        storage_log_debug("ERROR", "Could not save the GPS position");
    }
    storage_log_debug("GPS", have_old ? "Station moved beyond the limit: position updated" : "First position saved");
    return have_old ? GPS_MOVED : GPS_NEW_POSITION;
}

void sim7600_get_status(modem_status_t *out_status)
{
    if (out_status) {
        memcpy(out_status, &s_modem_status, sizeof(modem_status_t));
    }
}

void sanitize_phone_number(char *dest, const char *src, size_t dest_size)
{
    if (!dest || !src || dest_size == 0) return;
    while (*src == ' ' || *src == '"') src++;

    /* Extract pure digits (and initial '+') */
    char raw[32];
    size_t ri = 0;
    if (*src == '+') {
        raw[ri++] = '+';
        src++;
    }
    while (*src && ri < sizeof(raw) - 1) {
        if (*src >= '0' && *src <= '9') {
            raw[ri++] = *src;
        }
        src++;
    }
    raw[ri] = '\0';

    const char *digits = raw;
    if (digits[0] == '+') digits++;

    /* Remove legacy 1991 or 199 prefixes */
    if (strncmp(digits, "1991", 4) == 0) digits += 4;
    else if (strncmp(digits, "199", 3) == 0) digits += 3;

    /* If it starts with 91 and has 12 digits total -> 10-digit mobile */
    if (strncmp(digits, "91", 2) == 0 && strlen(digits) == 12) {
        digits += 2;
    } else if (digits[0] == '0' && strlen(digits) == 11) {
        digits += 1;
    }

    /* If it is a 10-digit Indian number, prepend +91 */
    if (strlen(digits) == 10) {
        snprintf(dest, dest_size, "+91%s", digits);
    } else if (raw[0] == '+') {
        snprintf(dest, dest_size, "+%s", digits);
    } else {
        snprintf(dest, dest_size, "%s", digits);
    }
}

/* The ESP32's sequence: AT+CMGF, AT+CSCA?, AT+CMGS, the text, 100 ms, then Ctrl+Z */
/* v6.9.55: true once the text and Ctrl+Z have gone to the modem: from then on the network may have it,
 * whether or not +CMGS comes, so the reply must not be sent again */
static bool s_sms_handed_over = false;

static bool __attribute__((noinline)) send_sms_to_number(const char *number, const char *message)
{
    char cap[128] = "";
    s_sms_handed_over = false;

    ask("ATE0\r\n", "OK", 500);

    /* 1. Set text mode */
    clear_rx();
    send_raw("AT+CMGF=1\r\n");
    if (!wait_response("OK", 1000, cap, sizeof(cap))) {
        report_progress("CMGF=1 FAIL     ");
        return false;
    }

    /* 3. Query SMS Service Center Address (SMSC) for diagnostics (do not overwrite SIM native SMSC) */
    clear_rx();
    send_raw("AT+CSCA?\r\n");
    if (wait_response("+CSCA:", 1000, cap, sizeof(cap))) {
        char smsc_log[64];
        snprintf(smsc_log, sizeof(smsc_log), "SMSC: %s", cap);
        storage_log_debug("SMS", smsc_log);
    }

    /* 4. Initiate AT+CMGS */
    char sms_cmd[64];
    snprintf(sms_cmd, sizeof(sms_cmd), "AT+CMGS=\"%s\"\r", number);
    clear_rx();
    send_raw(sms_cmd);
    if (!wait_response(">", 5000, cap, sizeof(cap))) {
        /* Cancel input mode if prompt not received */
        const char esc[] = {0x1B, '\0'};
        send_raw(esc);
        wait_response("OK", 1000, NULL, 0);
        char err_log[80];
        snprintf(err_log, sizeof(err_log), "No '>' prompt. Cap: %s", cap);
        storage_log_debug("SMS", err_log);
        if (strstr(cap, "+CMS ERROR:")) {
            char *p = strstr(cap, "+CMS ERROR:");
            char err_txt[17];
            snprintf(err_txt, sizeof(err_txt), "%-16.16s", p + 1);
            report_progress(err_txt);
        } else {
            report_progress("NO '>' PROMPT   ");
        }
        return false;
    }

    /* Wait 50ms before sending payload after '>' prompt */
    delay_ms(50);

    /* 5. Clean message text; Ctrl+Z (0x1A) follows separately */
    char send_buf[300];
    size_t slen = 0;
    while (*message && slen < sizeof(send_buf) - 2) {
        if (*message != 0x1A) {
            send_buf[slen++] = *message;
        }
        message++;
    }
    /* A CR makes the SIM7600 open a new input line (the second ">" in the log), so end on text */
    while (slen > 0 && (send_buf[slen - 1] == '\r' || send_buf[slen - 1] == '\n')) {
        slen--;
    }
    send_buf[slen] = '\0';

    clear_rx();
    UART_Send(UART_MODEM, (uint8_t *)send_buf, slen, BLOCKING);
    delay_ms(100); /* Breather before the transmit surge */
    uint8_t ctrl_z = 0x1A;
    UART_Send(UART_MODEM, &ctrl_z, 1, BLOCKING);
    s_sms_handed_over = true;

    /* 6. Wait for cellular network SMS acknowledgement */
    /* The ESP32 waits 20s, but the SIM7600 answers nothing else until this ends, so give it longer.
     * v6.9.55: BSNL on LTE took 102 s (001903, 14 Nov 08:22: +CMGS: 36 came after the 60 s wait had
     * given up; the retry sent the reply a second time). So after 60 s it waits up to SMS_CMGS_MORE_MS
     * more, for +CMGS or an error, before calling it unknown. */
    /* Review, build 9: waited in 30 s pieces with a watchdog check-in, as 60 + 120 s in one go
     * passed the Modem task's 180 s limit (LCD on) and restarted the unit mid-send */
    bool confirmed = false;
    uint32_t waited_ms = 0;
    const uint32_t total_ms = 60000 + SMS_CMGS_MORE_MS;
    /* Build 12 (review): cap still held the '>' prompt's capture; a timeout leaves it as it is, so
     * anything in it with "ERROR" would have been taken as the network refusing, and resent */
    cap[0] = '\0';
    while (!confirmed && waited_ms < total_ms) {
        hal_power_heartbeat();
        confirmed = wait_response("+CMGS:", 30000, cap, sizeof(cap));
        waited_ms += 30000;
        if (confirmed || strstr(cap, "ERROR")) {
            break;
        }
        if (waited_ms == 60000) {
            storage_log_debug("SMS", "No confirmation in 60 s: still waiting for the network");
            report_progress("WAITING NETWORK ");
        }
        if (sim7600_is_cancel_requested()) {
            break;
        }
    }
    hal_power_heartbeat();
    if (!confirmed && strstr(cap, "ERROR")) {
        /* +CMS ERROR (network refused) or a plain ERROR (modem rejected the text): not sent, a
         * retry is safe (review, build 9: only +CMS ERROR counted before) */
        s_sms_handed_over = false;
    }
    if (confirmed) {
        report_progress("STATUS SENT OK  ");
        char ok_log[80];
        snprintf(ok_log, sizeof(ok_log), "SMS Sent OK: %s", cap);
        storage_log_debug("SMS", ok_log);
        return true;
    } else {
        char fail_log[80];
        snprintf(fail_log, sizeof(fail_log), "SMS Send Failed: %s", cap);
        storage_log_debug("SMS", fail_log);
        if (strstr(cap, "+CMS ERROR:")) {
            char *p = strstr(cap, "+CMS ERROR:");
            char err_txt[17];
            snprintf(err_txt, sizeof(err_txt), "%-16.16s", p + 1);
            report_progress(err_txt);
        } else if (strstr(cap, "ERROR")) {
            report_progress("CMD ERROR       ");
        } else {
            report_progress("NO NETWORK REPLY");   /* v6.9.63: was "NET TIMEOUT 60S" after a 3-min wait */
        }
        return false;
    }
}

/* After a send with no confirmation: does the modem still answer? ESC leaves text input. */
static bool __attribute__((noinline)) sms_modem_answers(void)
{
    const char esc[] = {0x1B, '\0'};
    ask(esc, "OK", 3000);
    delay_ms(500);
    return ask("AT\r\n", "OK", 3000);
}

static void sms_log_query(const char *cmd)
{
    ask(cmd, "OK", 2000);
}

/* v6.9.63: the last send was handed to the network but never confirmed (it may well have arrived) */
bool sim7600_sms_maybe_sent(void)
{
    return s_sms_handed_over;
}

bool sim7600_send_sms(const char *dest_phone, const char *message)
{
    if (!dest_phone || !message) return false;

    char sanitized[24];
    sanitize_phone_number(sanitized, dest_phone, sizeof(sanitized));

    /* The ESP32 dials the plain 10-digit number. The +91 form is what last worked on this modem. */
    const char *plain = (strncmp(sanitized, "+91", 3) == 0 && strlen(sanitized) == 13) ? (sanitized + 3) : sanitized;

    /* SMS needs more than a data connection: show what the network has granted */
    sms_log_query("AT+CREG?\r\n");
    sms_log_query("AT+CPSI?\r\n");
    sms_log_query("AT+CGSMS?\r\n");

    char line[64];
    snprintf(line, sizeof(line), "Sending to %s", plain);
    storage_log_debug("SMS", line);
    /* v6.9.55: not while SMS are still coming in (see note_sms_arrival) */
    wait_sms_quiet(SMS_QUIET_MS, SMS_QUIET_MAX_MS);
    if (send_sms_to_number(plain, message)) {
        return true;
    }
    if (sim7600_is_cancel_requested()) {
        return false;
    }
    /* v6.9.55: handed to the network with no answer either way. It may well arrive (it did, twice,
     * at 08:24 on 14 Nov), so it is not sent again: a missing reply can be asked for again, a
     * repeated one can't be taken back. ESC in case the modem is still in text input. */
    if (s_sms_handed_over) {
        bool alive = sms_modem_answers();
        storage_log_debug("SMS", alive ? "Reply not confirmed: not resent"
                                       : "Reply not confirmed, modem silent: not resent");
        /* v6.9.63: said as it is. 1922, 18 Nov 12:08: no +CMGS in 226 s, yet the phone had it at 12:09;
         * "failed" on the LCD invites a second send, and the office gets two */
        report_progress("MAY HAVE SENT   ");
        return false;
    }

    /* Second try on automatic network mode: on 4G only, SMS relies on the network carrying it */
    bool answers = sms_modem_answers();
    storage_log_debug("SMS", answers ? "Modem still answers after the failed send" : "Modem silent after the failed send: restarting it");
    report_progress("TRYING AUTO NET ");
    if (!answers) {
        sim7600_power_off();
        if (!sim7600_power_on()) {
            report_progress("MODEM FAIL      ");
            return false;
        }
    }

    clear_rx();
    send_raw("AT+CNMP=2\r\n");
    s_radio_mode_auto = true;
    wait_response("OK", 2000, NULL, 0);

    char reg[48];
    for (int i = 0; i < 15; i++) {
        delay_ms(2000);
        reg[0] = '\0';
        clear_rx();
        send_raw("AT+CREG?\r\n");
        if (wait_response("+CREG:", 1500, reg, sizeof(reg)) && (strstr(reg, ",1") || strstr(reg, ",5"))) {
            break;
        }
    }
    sms_log_query("AT+CPSI?\r\n");

    snprintf(line, sizeof(line), "Retrying as %s on automatic network mode", sanitized);
    storage_log_debug("SMS", line);
    if (send_sms_to_number(sanitized, message)) {
        return true;
    }
    if (s_sms_handed_over) {
        report_progress("MAY HAVE SENT   ");     /* v6.9.63: as for the first try */
    }
    return false;
}

/* kind 'F': SEND STATUS SMS from the keypad, to the status number. 'C': an office query by SMS,
 * answered to the sender (as the ESP32's STATUS-F / STATUS-C) */
static bool status_sms(const telemetry_data_t *telem, int csq_dbm, char kind, const char *dest_phone);

bool sim7600_transmit_status_sms(const telemetry_data_t *telem, int csq_dbm)
{
    return status_sms(telem, csq_dbm, 'F', STATUS_SMS_DEST_NUMBER);
}

static bool status_sms(const telemetry_data_t *telem, int csq_dbm, char kind, const char *dest_phone)
{
    if (!telem || !dest_phone) return false;

    s_cancel_requested = false;
    report_progress("STARTING SMS... ");

    bool we_powered = false;
    /* Ensure modem is powered on and registered */
    if (!s_modem_status.is_registered) {
        storage_log_debug("SMS", "Modem idle, booting SIM7600 for status SMS...");
        if (!sim7600_power_on() || sim7600_is_cancel_requested()) {
            storage_log_debug("SMS", "Failed to boot/register modem for SMS!");
            report_progress(sim7600_is_cancel_requested() ? "SEND CANCELLED  " : "MODEM FAIL      ");
            sim7600_power_off();
            return false;
        }
        we_powered = true;
    }

    if (sim7600_is_cancel_requested()) {
        report_progress("SEND CANCELLED  ");
        if (we_powered) sim7600_power_off();
        return false;
    }

    /* Refresh live CSQ before composing status SMS */
    report_progress("READING CSQ...  ");
    clear_rx();
    send_raw("AT+CSQ\r\n");
    static char csq_cap[64];   /* Statics here: only ever run holding the modem, one at a time */
    if (wait_response("+CSQ:", 1000, csq_cap, sizeof(csq_cap))) {
        int csq = 99, ber = 99;
        char *p = strstr(csq_cap, "+CSQ: ");
        if (p) {
            text_scan(p, "+CSQ: %d,%d", &csq, &ber);
            s_modem_status.csq_val = csq;
            s_modem_status.csq_dbm = (csq == 99) ? -113 : (-113 + 2 * csq);
            csq_dbm = s_modem_status.csq_dbm;
        }
    }

    char csq_step[17];
    snprintf(csq_step, sizeof(csq_step), "CSQ: %d dBm    ", csq_dbm);
    report_progress(csq_step);
    delay_ms(500);

    const char *network_name = STATUS_SMS_NETWORK_NAME;
    const char *stn_type = (UNIT_CFG == KSNDMC_TWS) ? "TWS" : "TRG";
    const char *stn_id = flash_nvram_get_station_id();
    /* The status SMS carries the number without its leading zeros: 001923 goes as 1923 */
    while (stn_id[0] == '0' && stn_id[1] != '\0') {
        stn_id++;
    }

    /* Format timestamp in ISO: YYYY-MM-DDTHH:MM */
    static char time_iso[24];
    strcpy(time_iso, "2026-01-01T00:00");
    if (strlen(telem->present_time) >= 12) {
        snprintf(time_iso, sizeof(time_iso), "%.4s-%.2s-%.2sT%.2s:%.2s",
                 telem->present_time, telem->present_time + 4, telem->present_time + 6,
                 telem->present_time + 8, telem->present_time + 10);
    }

    /* ESP32 flow: the last field is the last record the server got, not the slot in progress */
    static char slot_iso[24];
    strcpy(slot_iso, "0000-00-00T00:00");
    const char *ll = flash_nvram_get_last_logged(); /* "DD-MM-YYYY HH:MM" */
    if (strlen(ll) >= 16 && ll[2] == '-' && ll[5] == '-') {
        snprintf(slot_iso, sizeof(slot_iso), "%.4s-%.2s-%.2sT%.5s", ll + 6, ll + 3, ll, ll + 11);
    }

    static char calib_date[12];
    strcpy(calib_date, "0000-00-00");
    #if (UNIT_CFG == KSNDMC_TWS)
    /* TWS has no rain gauge, so field calibration doesn't apply */
    const char *calib_status = "CLB-NA";
    #else
    /* Last field calibration (ESP32 flow): date and result, FAIL if never calibrated */
    const char *calib_result = flash_nvram_get_calib_result();
    if (calib_result[0]) {
        snprintf(calib_date, sizeof(calib_date), "%.10s", calib_result);
    }
    const char *calib_status = strstr(calib_result, "PASS") ? "CLB-OK" : "CLB-FAIL";
    #endif

    const char *sd_status = storage_sd_is_ok() ? "SDC-OK" : "SDC-FAIL";

    /* Exact ESP32 format:
     * <NETWORK>,<STATION_TYPE>,STATUS-F,<STATION_ID>,<YYYY-MM-DDTHH:MM>,<UNIT_VER>,15,<CSQ_DBM>,<BAT1>,<BAT2>,<SOLAR_CHARGING>,<SD_STATUS>,<CALIB_STATUS>,<CALIB_DATE>,<LAST_REC_DATE_TIME>,0\r\n
     */
    static char status_msg[256];   /* Static: also runs from the slot, on the main task's stack */
    char bat_str[8];
    fmt_fixed(bat_str, sizeof(bat_str), telem->bat1_volt, 4, 1);
    snprintf(status_msg, sizeof(status_msg),
        "%s,%s,STATUS-%c,%s,%s,%s,15,%04d,%s,%s,%c,%s,%s,%s,%s,0\r\n",
        network_name,
        stn_type,
        kind,
        stn_id,
        time_iso,
        UNIT_NAME,           /* v7.01: the unit name (TRGL-BIH-7.01), as the ESP32 units send theirs */
        csq_dbm,
        bat_str, /* The server shows only this first battery field, so it carries the real voltage */
        bat_str,
        'N',    /* SOLAR_CHARGING: kept for the format, solar taken off (user, 2026-11-13) */
        sd_status,
        calib_status,
        calib_date,
        slot_iso
    );

    report_progress("SENDING SMS...  ");
    storage_log_debug("SMS", status_msg);
    bool ok = sim7600_send_sms(dest_phone, status_msg);
#if ENABLE_OTA
    if (kind == 'F' && !sim7600_is_cancel_requested()) {
        /* v6.9.66: SEND STATUS from the keypad also goes to the office page (ota.c) */
        report_progress("OFFICE CHECK... ");
        ota_keypad_status(telem, csq_dbm, sim7600_slot_network(), s_modem_status.carrier);
    }
#endif

    if (we_powered) {
        delay_ms(1500);
        report_progress("MODEM POWER OFF ");
        sim7600_power_off();
    }
    return ok;
}

/* GPS SMS, as the ESP32's SEND GPS (gprs_health.ino get_lat_long_date_time):
 *   <NETWORK>,<STATION_TYPE>,STAT_AD-<F|C>,<STATION_ID>,<YYYY-MM-DDTHH:MM>,SIM_1,<CSQ_DBM>,<LAT>,<LON>,0.0
 * F = asked from the field (keypad), C = asked from the console/office by SMS. The position sent is always
 * the saved one (a search saves its fix first); none saved yet sends 0.000000 as the ESP32 does. The modem must be on. */
static void fmt_udeg(char *out, size_t size, int32_t udeg)
{
    uint32_t a = (udeg < 0) ? (uint32_t)(-(int64_t)udeg) : (uint32_t)udeg;
    snprintf(out, size, "%s%lu.%06lu", (udeg < 0) ? "-" : "", (unsigned long)(a / 1000000UL), (unsigned long)(a % 1000000UL));
}

/* Builds the message only, and returns: callers send it with sim7600_send_sms() at their own
 * level, so this frame isn't added on top of that deep path (the modem task's stack is short) */
const char *sim7600_build_gps_sms(char kind, const char *present_time)
{
    /* Static: the modem task's stack is the shortest. Both callers hold the modem, so never at once. */
    static char msg[160], lat_s[16], lon_s[16], time_iso[24], csq_cap[64];
    int32_t lat = 0, lon = 0;
    if (!flash_nvram_get_location(&lat, &lon)) {
        lat = 0;
        lon = 0;
    }
    fmt_udeg(lat_s, sizeof(lat_s), lat);
    fmt_udeg(lon_s, sizeof(lon_s), lon);

    const char *stn_id = flash_nvram_get_station_id();
    while (stn_id[0] == '0' && stn_id[1] != '\0') {
        stn_id++;   /* Without leading zeros, as the status SMS */
    }
    strcpy(time_iso, "2026-01-01T00:00");
    if (present_time && strlen(present_time) >= 12) {
        snprintf(time_iso, sizeof(time_iso), "%.4s-%.2s-%.2sT%.2s:%.2s",
                 present_time, present_time + 4, present_time + 6, present_time + 8, present_time + 10);
    }

    clear_rx();
    send_raw("AT+CSQ\r\n");
    if (wait_response("+CSQ:", 2000, csq_cap, sizeof(csq_cap))) {
        int csq = 99;
        char *p = strstr(csq_cap, "+CSQ:");
        if (p && text_scan(p + 5, "%d", &csq) == 1) {
            s_modem_status.csq_dbm = (csq == 99) ? -113 : (-113 + 2 * csq);
        }
    }

    snprintf(msg, sizeof(msg), "%s,%s,STAT_AD-%c,%s,%s,SIM_1,%04d,%s,%s,0.0\r\n",
             STATUS_SMS_NETWORK_NAME, (UNIT_CFG == KSNDMC_TWS) ? "TWS" : "TRG", kind, stn_id, time_iso,
             s_modem_status.csq_dbm, lat_s, lon_s);
    storage_log_debug("SMS", msg);
    return msg;
}

/* SMS listening (v6.9.45). A slot registers in 4G-only mode (CNMP=38) for data; on BSNL that leaves
 * no voice/SMS registration, so SMS sent to the unit are never delivered (001903, 2026-11-13: none
 * arrived in any slot; at 12:16 with the LCD on, in automatic mode, on LTE with +CREG: 0,1, both came at
 * once). After the slot's data, automatic mode (CNMP=2) for the listening window, until CREG shows
 * voice/SMS registration (10 s at most). True if registered for SMS. */
bool sim7600_prepare_sms_listen(bool rejoin)
{
    char cap[48];
    clear_rx();
    send_raw("AT+CNMP=2\r\n");
    s_radio_mode_auto = true;
    wait_response("OK", 2000, NULL, 0);
    /* v6.9.55 (build 7): always leave the network and join again (COPS=2, COPS=0), as v6.9.47, once
     * no SMS is arriving. Build 6 joined again only when automatic mode showed no CREG in 15 s;
     * on BSNL LTE CREG showed at once, so there was never a fresh attach, and Jio/Airtel SMS waited
     * for those centres' own retry timers (1-1.5 h, 001903, 14 Nov afternoon). A fresh attach is what
     * makes the network tell a waiting SMS centre the phone is back (13 Nov 12:51: delivered 34 s
     * after). The Airtel repeat (09:31:17: an SMS arrived 1 s before COPS=2, so its acknowledgement
     * never went out) is avoided by waiting for SMS quiet first and staying on the network if one
     * came. */
    for (int i = 0; i < 3; i++) {
        clear_rx();
        send_raw("AT+CREG?\r\n");
        if (wait_response("+CREG: ", 1000, cap, sizeof(cap)) && (strstr(cap, ",1") || strstr(cap, ",5"))) {
            break;
        }
        delay_ms(1000);
    }
    delay_ms(2000);        /* An SMS waiting at our own operator's centre comes now */
    /* Review, build 9: an SMS arriving no longer skips the re-join (that left Jio/Airtel SMS waiting
     * whenever a BSNL one came first). The re-join waits until none has arrived for SMS_QUIET_MS, so
     * each acknowledgement is out; only if they keep coming for SMS_QUIET_MAX_MS does it stay on. */
    if (!wait_sms_quiet(SMS_QUIET_MS, SMS_QUIET_MAX_MS)) {
        storage_log_debug("SMS", "Listening: SMS arriving, staying on");
        return true;
    }
    /* Build 19: with every slot listening, only one slot in SMS_REJOIN_EVERY_SLOTS leaves and joins
     * again (13-20 s of modem time each on BSNL, 1922, 16 Nov evening). The others listen as they
     * are: SMS from the SIM's own operator come anyway, another operator's at the next re-join. */
    if (!rejoin) {
        storage_log_debug("SMS", "Listening: auto mode, staying on (rejoin hourly)");
        return true;
    }
#if !SMS_REJOIN_AIRTEL_IOT
    /* Build 17: not on an Airtel IoT SIM, until it is known whether the leave-and-join is what made
     * its searches slow. 1922, 16 Nov: after the 16:02 window (still searching 20 s after COPS=0,
     * then power-off) the next three switch-ons took 65-90 s to register and two ended on 2G with
     * data refused; before it, about 15 s on LTE. No SMS has reached that SIM either way. */
    if (s_sim_airtel_iot) {
        storage_log_debug("SMS", "Listening: Airtel IoT, no rejoin");
        return true;
    }
#endif
    storage_log_debug("SMS", "Listening: leave and rejoin network");
    ask("AT+COPS=2\r\n", "OK", 10000);
    delay_ms(1000);
    /* Checked and tried again: a modem left in COPS=2 has no network at all until power-off, which
     * with the LCD on can be a long time (review, v6.9.50) */
    bool auto_ok = false;
    for (int t = 0; t < 2 && !auto_ok; t++) {
        if (t) {
            delay_ms(2000);
        }
        auto_ok = ask("AT+COPS=0\r\n", "OK", 20000);
    }
    if (!auto_ok) {
        storage_log_debug("ERROR", "COPS=0 refused twice");
    }
    /* Build 16: 60 checks, was 20. On an Airtel IoT SIM the modem was still searching (+CREG: 0,2)
     * 20 s after COPS=0 and the window ran with no SMS registration, so a command sent to the unit
     * was not delivered (1922, 16 Nov 16:02; BSNL re-joins in about 4 s). */
    const portTickType joined_from = xTaskGetTickCount();
    for (int i = 0; i < SMS_REJOIN_WAIT_SEC; i++) {
        clear_rx();
        send_raw("AT+CREG?\r\n");
        if (wait_response("+CREG: ", 1000, cap, sizeof(cap)) && (strstr(cap, ",1") || strstr(cap, ",5"))) {
            static char msg[72];   /* Static: keeps this path's stack as it was */
            snprintf(msg, sizeof(msg), "Listening: SMS registered %lus after rejoin",
                     (unsigned long)((xTaskGetTickCount() - joined_from) / configTICK_RATE_HZ));
            storage_log_debug("SMS", msg);
            return true;
        }
        hal_power_heartbeat();
        delay_ms(1000);
    }
    snprintf(cap, sizeof(cap), "Listening: no SMS registration in %ds", SMS_REJOIN_WAIT_SEC);
    storage_log_debug("SMS", cap);
    return false;
}

/* ---- SMS commands (v6.9.41, sms_cmd.c) ---- */
#define SMS_INBOX_MAX 4
typedef struct {
    int index;          /* Its place in the SIM's store, to delete just this one */
    char from[24];
    char ts[24];        /* SMS centre time stamp "yy/MM/dd,hh:mm:ss+zz" */
    char body[168];
} sms_in_t;
static sms_in_t s_inbox[SMS_INBOX_MAX];     /* Static: runs in the slot, on the main task's stack */
static char s_sms_reply[160];

/* Build 9 (001903, 14 Nov 16:00): Airtel delivered a morning's worth of commands at once (GET_GPS,
 * GET_STATUS, GET_NUM, several of each); each reply took BSNL 1-2 min to confirm and the slot ran
 * 5 min. A GET_ command (read-only) from a sender who got the same answer in the last
 * SMS_GET_REPEAT_MIN minutes is not answered again: the answer would be the same. SET_ commands
 * always run. */
typedef struct {
    char num[11];
    uint8_t cmd;
    portTickType at;
} sms_answered_t;
static sms_answered_t s_answered[6];

static bool sms_get_answered_lately(const sms_in_t *m)
{
    static char arg[96];
    static char body[sizeof(m->body)];
    char num[11];
    memcpy(body, m->body, sizeof(body));
    body[sizeof(body) - 1] = '\0';
    sms_decode_ucs2(body);
    const sms_cmd_t cmd = sms_cmd_parse(body, arg, sizeof(arg));
    if ((cmd != SMS_CMD_GET_STATUS && cmd != SMS_CMD_GET_GPS && cmd != SMS_CMD_GET_CONFIG && cmd != SMS_CMD_GET_NUM)
        || !sms_number_last10(m->from, num)) {
        return false;
    }
    const portTickType now = xTaskGetTickCount();
    const portTickType window = (portTickType)SMS_GET_REPEAT_MIN * 60u * configTICK_RATE_HZ;
    int oldest = 0;
    for (int i = 0; i < (int)(sizeof(s_answered) / sizeof(s_answered[0])); i++) {
        sms_answered_t *a = &s_answered[i];
        if (a->num[0] && a->cmd == (uint8_t)cmd && strcmp(a->num, num) == 0 && (now - a->at) < window) {
            char msg[96];
            snprintf(msg, sizeof(msg), "Same request from %s %lus ago: not answered",
                     num, (unsigned long)((now - a->at) / configTICK_RATE_HZ));
            storage_log_debug("SMS", msg);
            return true;
        }
        if (!a->num[0] || (now - a->at) > (now - s_answered[oldest].at)) {
            oldest = i;
        }
    }
    memcpy(s_answered[oldest].num, num, sizeof(num));
    s_answered[oldest].cmd = (uint8_t)cmd;
    s_answered[oldest].at = now;
    return false;
}


/* Quoted field i of a +CMGR header line (0 state, 1 sender, 2 name, 3 time stamp); empty if not there or too long */
static void sms_field(const char *p, const char *line_end, int i, char *out, size_t size)
{
    out[0] = '\0';
    for (int quote = 0; p < line_end; p++) {
        if (*p != '"') {
            continue;
        }
        if (quote++ == i * 2) {
            const char *e = strchr(p + 1, '"');
            if (e && e < line_end && (size_t)(e - p - 1) < size) {
                memcpy(out, p + 1, (size_t)(e - p - 1));
                out[e - p - 1] = '\0';
            }
            return;
        }
    }
}

/* 7.07: the list gives only the places of the messages; each is then read by itself with AT+CMGR=<i>, and sender,
 * time and text come from that answer. In the list a message's text could hold a whole "+CMGL: ..." line with an
 * office number in it, and was taken as a command from that number. A place named in a text is harmless: what is
 * read there is what the modem holds. The text is always whole too, however long the list (a cut command,
 * "SET_STN_ID 19" of 1903, must never run). One the modem does not give now stays for the next check. */
static int __attribute__((noinline)) read_inbox(const char *list)
{
    int n = 0, places[SMS_INBOX_MAX];
    for (const char *p = strstr(list, "+CMGL: "); p && n < SMS_INBOX_MAX; p = strstr(p + 7, "+CMGL: ")) {
        const int place = atoi(p + 7);
        bool known = (p[7] < '0' || p[7] > '9' || !strstr(p, "\r\n"));    /* Or a line cut short by the buffer */
        for (int i = 0; i < n; i++) {
            known = known || places[i] == place;
        }
        if (!known) {
            places[n++] = place;
        }
    }
    int got = 0;
    for (int i = 0; i < n; i++) {
        char cmd[24];
        snprintf(cmd, sizeof(cmd), "AT+CMGR=%d\r\n", places[i]);
        clear_rx();
        s_log_quiet = true;
        s_list_wait = true;     /* "ERROR" in the text is not the modem's */
        send_raw(cmd);
        const bool whole = wait_response("\r\nOK\r\n", 3000, s_sms_capture2, sizeof(s_sms_capture2));
        s_list_wait = false;
        s_log_quiet = false;
        const char *p = whole ? strstr(s_sms_capture2, "+CMGR: ") : NULL;
        const char *line_end = p ? strstr(p, "\r\n") : NULL;
        if (!line_end) {
            continue;
        }
        sms_in_t *m = &s_inbox[got++];
        m->index = places[i];
        sms_field(p, line_end, 1, m->from, sizeof(m->from));
        sms_field(p, line_end, 3, m->ts, sizeof(m->ts));
        const char *body = line_end + 2;
        const char *stop = line_end;        /* The last OK: the text may have one of its own */
        for (const char *k = strstr(line_end, "\r\nOK"); k; k = strstr(k + 1, "\r\nOK")) {
            stop = k;
        }
        sms_copy_body(m->body, sizeof(m->body), body, stop > body ? (size_t)(stop - body) : 0);
    }
    return got;
}

static bool sender_is_office(const char *from, const remote_settings_t *r)
{
    for (int i = 0; i < REMOTE_MAX_NUMBERS; i++) {
        if (r->numbers[i][0] && sms_number_same(from, r->numbers[i])) {
            return true;
        }
    }
    return false;
}

static int office_count(const remote_settings_t *r)
{
    int c = 0;
    for (int i = 0; i < REMOTE_MAX_NUMBERS; i++) {
        c += (r->numbers[i][0] != '\0');
    }
    return c;
}

static void reply(const char *to, const char *text)
{
    storage_log_debug("SMS", text);
    sim7600_send_sms(to, text);
}

/* 7.07: the commands that only the office may give, by SMS or from its page (ota.c, signed there): out gets the
 * answer, starting with the station ID. False: not done. */
static bool change_run(sms_cmd_t cmd, const char *arg, char *out, size_t osz)
{
    static remote_settings_t r;
    const char *stn = flash_nvram_get_station_id();
    bool ok = true;
    flash_nvram_get_remote(&r);
    switch (cmd) {
    case SMS_CMD_GET_NUM: {
        int len = snprintf(out, osz, "STN %s OFFICE NUMBERS:", stn);
        for (int i = 0; i < REMOTE_MAX_NUMBERS && len > 0 && (size_t)len < osz; i++) {
            if (r.numbers[i][0]) {
                len += snprintf(out + len, osz - (size_t)len, " %s", r.numbers[i]);
            }
        }
        break;
    }
    case SMS_CMD_SET_TIME: {
        /* As the server's clock correction: the time only, the rain-day total is kept */
        char ts[15];
        if (sms_parse_time(arg, ts) && intermcu_ts14_believable(ts)) {
            hal_power_sync_rtc(ts);
            intermcu_update_time(ts);
            snprintf(out, osz, "STN %s TIME SET %.14s", stn, ts);
        } else {
            ok = false;
            snprintf(out, osz, "STN %s TIME NOT SET: use SET_TIME YYYYMMDDHHMMSS", stn);
        }
        break;
    }
    case SMS_CMD_SET_STN_ID: {
        static char id[12], old[12];
        ok = false;
        snprintf(old, sizeof(old), "%s", stn);
        if (!sms_parse_station_id(arg, STATION_ID_DIGITS, id, sizeof(id))) {
            snprintf(out, osz, "STN %s ID NOT SET: 1 to %d digits, not all 0", stn, STATION_ID_DIGITS);
        } else if (flash_nvram_set_station_id(id)) {
            ok = true;
            snprintf(out, osz, "STN %s ID SET: %s -> %s", id, old, id);
        } else {
            snprintf(out, osz, "STN %s ID NOT SET: flash write failed", stn);
        }
        break;
    }
    case SMS_CMD_SET_SERVER_2: {
        bool off = false;
        uint16_t port = 0;      /* Not &r.s2_port: a packed field may be unaligned */
        bool parsed = sms_parse_server2(arg, r.s2_host, sizeof(r.s2_host), &port, r.s2_path, sizeof(r.s2_path),
                                        r.s2_key, sizeof(r.s2_key), &off);
        r.s2_port = port;
        if (!parsed) {
            ok = false;
            snprintf(out, osz, "STN %s SERVER 2 NOT SET: host=..;port=..;path=/..;key=.. or OFF", stn);
            break;
        }
        if (off) {
            r.server_mode = 0;      /* Nothing to send to */
        }
        ok = flash_nvram_set_remote(&r);
        if (ok) {
            if (off) {
                snprintf(out, osz, "STN %s SERVER 2 OFF, MODE 0", stn);
            } else {
                snprintf(out, osz, "STN %s SERVER 2 SET %.40s:%u%.40s MODE %u", stn, r.s2_host, (unsigned)r.s2_port, r.s2_path, (unsigned)r.server_mode);
            }
        } else {
            snprintf(out, osz, "STN %s SERVER 2 NOT SET: flash write failed", stn);
        }
        break;
    }
    case SMS_CMD_SET_OTA_SERVER: {
        /* Kept on the card (OTASRV.DAT), read by ota.c at each check. Fixed length: the file is
         * overwritten in place. */
        static char host[44], text[64];
        uint16_t port = 80;
        bool off = false;
        if (!sms_parse_ota_server(arg, host, sizeof(host), &port, &off)) {
            ok = false;
            snprintf(out, osz, "STN %s OTA SERVER NOT SET: host [port], or OFF", stn);
        } else if (off) {
            storage_state_delete(OTA_SERVER_FILENAME);
            snprintf(out, osz, "STN %s OTA SERVER DEFAULT %s:%d", stn, OTA_SERVER_HOST, OTA_SERVER_PORT);
        } else {
            snprintf(text, sizeof(text), OTA_SERVER_FORMAT, host, (unsigned)port, 0U, 0U, 0U);  /* Not known to work yet */
            ok = storage_state_save(OTA_SERVER_FILENAME, text);
            snprintf(out, osz, ok ? "STN %s OTA SERVER SET %s:%u" : "STN %s OTA SERVER NOT SET: card write failed (%s:%u)",
                     stn, host, (unsigned)port);
        }
        break;
    }
    case SMS_CMD_SET_SERVER_MODE: {
        int mode = (arg[0] >= '0' && arg[0] <= '2' && arg[1] == '\0') ? arg[0] - '0' : -1;
        ok = false;
        if (mode < 0) {
            snprintf(out, osz, "STN %s MODE NOT SET: 0 server 1, 1 server 2, 2 both", stn);
        } else if (mode > 0 && !r.s2_host[0]) {
            snprintf(out, osz, "STN %s MODE NOT SET: set SERVER_2 first", stn);
        } else {
            r.server_mode = (uint8_t)mode;
            ok = flash_nvram_set_remote(&r);
            snprintf(out, osz, ok ? "STN %s MODE %d SET" : "STN %s MODE NOT SET: flash write failed", stn, mode);
        }
        break;
    }
    case SMS_CMD_ADD_NUM:
    case SMS_CMD_DEL_NUM: {
        char num[11];
        ok = false;
        if (!sms_one_number(arg, num)) {
            snprintf(out, osz, "STN %s NUMBER NOT CHANGED: give one 10-digit number", stn);
            break;
        }
        int at = -1, free_at = -1;
        for (int i = 0; i < REMOTE_MAX_NUMBERS; i++) {
            if (r.numbers[i][0] && strcmp(r.numbers[i], num) == 0) at = i;
            if (!r.numbers[i][0] && free_at < 0) free_at = i;
        }
        if (cmd == SMS_CMD_ADD_NUM) {
            if (at >= 0) {
                ok = true;
                snprintf(out, osz, "STN %s %s ALREADY AN OFFICE NUMBER", stn, num);
                break;
            }
            if (free_at < 0) {
                snprintf(out, osz, "STN %s LIST FULL (%d): DEL_NUM one first", stn, REMOTE_MAX_NUMBERS);
                break;
            }
            strcpy(r.numbers[free_at], num);
        } else {
            if (at < 0) {
                snprintf(out, osz, "STN %s %s IS NOT IN THE LIST", stn, num);
                break;
            }
            if (office_count(&r) <= 1) {
                snprintf(out, osz, "STN %s LAST OFFICE NUMBER: ADD_NUM another first", stn);
                break;
            }
            memset(r.numbers[at], 0, sizeof(r.numbers[at]));
        }
        const char *what = (cmd == SMS_CMD_ADD_NUM) ? "ADDED" : "REMOVED";
        ok = flash_nvram_set_remote(&r);
        if (ok) {
            snprintf(out, osz, "STN %s %s %s, %d OFFICE NUMBERS", stn, num, what, office_count(&r));
        } else {
            snprintf(out, osz, "STN %s %s NOT %s: flash write failed", stn, num, what);
        }
        break;
    }
    case SMS_CMD_ERASE_DATA: {
        /* The ID must match this unit's, padded or not (1903 or 001903) */
        char id[12] = "";
        /* Compared without leading zeros: a stored ID may be unpadded (Bihar 1923 vs 00001923) */
        const char *a = id, *b = stn;
        ok = sms_parse_station_id(arg, STATION_ID_DIGITS, id, sizeof(id));
        if (ok) {
            while (*a == '0' && a[1]) a++;
            while (*b == '0' && b[1]) b++;
        }
        ok = ok && strcmp(a, b) == 0;
        if (!ok) {
            snprintf(out, osz, "STN %s NOT ERASED: send VARSHA ERASE_DATA %s (this unit's ID)", stn, stn);
            break;
        }
        data_erase_request();
        snprintf(out, osz, "STN %s ERASING ALL DATA (records, backlog, rain total)", stn);
        break;
    }
    case SMS_CMD_STOP:
    case SMS_CMD_RESUME: {
        uint8_t stop = (cmd == SMS_CMD_STOP) ? 1 : 0;
        if (r.sending_stopped == stop) {
            snprintf(out, osz, stop ? "STN %s SENDING ALREADY STOPPED" : "STN %s ALREADY SENDING", stn);
            break;
        }
        r.sending_stopped = stop;
        ok = flash_nvram_set_remote(&r);
        if (!ok) {
            snprintf(out, osz, "STN %s NOT CHANGED: flash write failed", stn);
        } else if (stop) {
            storage_log_debug("ERROR", "Sending stopped by the office: kept, not sent");
            snprintf(out, osz, "STN %s SENDING STOPPED. Records kept on unit, SMS still answered. VARSHA RESUME to restart", stn);
        } else {
            storage_log_debug("ERROR", "Sending resumed (VARSHA RESUME)");
            snprintf(out, osz, "STN %s SENDING RESUMED from the next slot", stn);
        }
        break;
    }
    default:
        ok = false;
        snprintf(out, osz, "STN %s UNKNOWN COMMAND. VARSHA GET_STATUS GET_GPS GET_CONFIG SET_TIME SET_STN_ID SET_SERVER_2 SET_SERVER_MODE ADD_NUM DEL_NUM GET_NUM", stn);
        break;
    }
    return ok;
}

bool sim7600_office_change(const char *text, char *out, size_t size)
{
    static char body[190], arg[176];
    snprintf(body, sizeof(body), "VARSHA %s", text);
    const bool ok = change_run(sms_cmd_parse(body, arg, sizeof(arg)), arg, out, size);
    storage_log_debug("SMS", out);
    return ok;
}

/* One command from one sender. The reply goes to the sender, starting with the station ID. */
static void sms_run(sms_in_t *m, const telemetry_data_t *telemetry)
{
    static char arg[96];
    static remote_settings_t r;
    /* Some phones send UCS2 (a Kannada or Hindi keyboard, a special character): hex in text mode */
    if (sms_decode_ucs2(m->body)) {
        storage_log_debug("SMS", "UCS2 message decoded");
    }
    sms_cmd_t cmd = sms_cmd_parse(m->body, arg, sizeof(arg));
    if (cmd == SMS_CMD_NONE) {
        return;
    }
    /* A SIM in the field can hold commands from long ago: until v6.9.43 none was ever read or deleted.
     * One sent more than SMS_MAX_AGE_MIN ago is dropped unrun (an old SET_TIME would set a wrong time).
     * With no valid clock the age is unknown and it runs. */
    long age = 0;
    if (sms_age_minutes(m->ts, telemetry->present_time, &age) && age > SMS_MAX_AGE_MIN) {
        char msg[96];
        snprintf(msg, sizeof(msg), "SMS command sent %ld min ago (%.17s): too old, not run", age, m->ts);
        storage_log_debug("SMS", msg);
        return;
    }
    char from10[11];
    if (!sms_number_last10(m->from, from10)) {
        storage_log_debug("SMS", "Command from non-phone sender: ignored");
        return;
    }
    const char *stn = flash_nvram_get_station_id();
    char *out = s_sms_reply;
    const size_t osz = sizeof(s_sms_reply);
    flash_nvram_get_remote(&r);

    /* 7.06: an advert or private message with a '#' in it got "UNKNOWN COMMAND" as an answer. Office
     * numbers, and anyone who wrote VARSHA, still get it. */
    if (cmd == SMS_CMD_UNKNOWN && !sms_has_keyword(m->body) && !sender_is_office(m->from, &r)) {
        return;
    }

    if (sms_cmd_needs_office(cmd) && !sender_is_office(m->from, &r)) {
        snprintf(out, osz, "STN %s: NOT ALLOWED from %s (office numbers only)", stn, from10);
        storage_log_debug("ERROR", "SMS command refused: sender is not an office number");
        if (sms_seen_in_hour(&s_seen, m->from, m->ts) < 2) {    /* 7.07: the first in an hour: each answer costs an SMS */
            reply(m->from, out);
        }
        return;
    }

    switch (cmd) {
    case SMS_CMD_GET_STATUS:
        status_sms(telemetry, s_modem_status.csq_dbm, 'C', m->from);
        return;
    case SMS_CMD_GET_GPS:
        sim7600_send_sms(m->from, sim7600_build_gps_sms('C', telemetry->present_time));
        return;
    case SMS_CMD_GET_CONFIG: {
        const char *v845 = fw_app_845_version();
        static char s2[64];
        strcpy(s2, "NONE");
        if (r.s2_host[0]) {
            snprintf(s2, sizeof(s2), "%.40s:%u", r.s2_host, (unsigned)r.s2_port);
        }
        snprintf(out, osz, "STN %s %s MAIN %s CTRL %s MODE %u S2 %s%.40s NUMS %d%s",
                 stn, (UNIT_CFG == KSNDMC_TRG) ? "KSNDMC_TRG" : (UNIT_CFG == BIHAR_TRG) ? "BIHAR_TRG" : "KSNDMC_TWS",
                 UNIT_NAME, (v845 && v845[0]) ? v845 : "----", (unsigned)r.server_mode, s2,
                 r.s2_host[0] ? r.s2_path : "", office_count(&r), r.sending_stopped ? " SENDING STOPPED" : "");
        break;
    }
    case SMS_CMD_SET_TIME: {
        /* Only a fresh one (review, v6.9.51): an SMS can wait hours for a listening slot, and an old
         * time set now moves the clock back over slots already sent. Its age is measured against the
         * network's time, not this unit's clock, which may be the very thing that is wrong (a fast
         * clock refused every SET_TIME; review, v6.9.52). 7.07: no network time: against this unit's (it ran,
         * hours old or not). A valid clock that is ahead then refuses it; the server's time corrects that one. */
        long set_age = 0;
        char net_ts[16];
        if (sms_age_minutes(m->ts, read_network_ts14(net_ts) ? net_ts : telemetry->present_time, &set_age) &&
            set_age > SMS_SET_TIME_MAX_AGE_MIN) {
            snprintf(out, osz, "STN %s TIME NOT SET: SMS was %ld min old. Send it again", stn, set_age);
            break;
        }
        change_run(cmd, arg, out, osz);
        break;
    }
    default:
        change_run(cmd, arg, out, osz);
        break;
    }
    reply(m->from, out);
}

/* The SIM's messages into cap. Waits for the list's own closing line: "OK" alone is also found
 * inside message text (build 14, review). */
static bool list_sms(char *cap, size_t cap_size)
{
    clear_rx();
    cap[0] = '\0';
    s_list_wait = true;
    send_raw("AT+CMGL=\"ALL\"\r\n");
    bool listed = wait_response("\r\nOK\r\n", 3000, cap, cap_size);
    s_list_wait = false;
    /* 7.06: a list longer than the 2 KB receive buffer (about 12 messages: operator adverts) never
     * showed its closing OK, so nothing was read or deleted and no command was seen again. Its start
     * is in s_rx_temp: read_inbox() reads the first few, they are deleted, the rest next time. */
    if (!listed && !cap[0] && strstr(s_rx_temp, "+CMGL: ")) {
        strncpy(cap, s_rx_temp, cap_size - 1);
        cap[cap_size - 1] = '\0';
        listed = true;
    }
    return listed;
}

/* True if the message is a command for this unit, whoever sent it and whether or not it will be run */
static bool sms_is_command(const sms_in_t *m)
{
    static char arg[96];                 /* Static: Modem task stack */
    static char body[sizeof(m->body)];
    memcpy(body, m->body, sizeof(body));
    body[sizeof(body) - 1] = '\0';
    sms_decode_ucs2(body);
    return sms_cmd_parse(body, arg, sizeof(arg)) != SMS_CMD_NONE;
}

bool sim7600_last_sms_check_had_command(void)
{
    return s_last_check_command;
}

int sim7600_check_incoming_sms(const telemetry_data_t *telemetry, bool in_slot)
{
    static bool s_list_error_logged = false;
    s_last_check_command = false;
    /* Polled every few seconds with the LCD on: wait for the end of the list, and log only a message */
    clear_rx();
    s_log_quiet = true;
    /* Text mode first: the modem starts in PDU mode at every power-on, where CMGL "ALL" is an ERROR.
     * Until v6.9.43 it was set only by sending an SMS, so commands were never seen (001903,
     * 2026-11-13 12:00: GET_STATUS and GET_CONFIG sent, no reply) */
    send_raw("AT+CMGF=1\r\n");
    wait_response("OK", 1000, NULL, 0);
    /* ALL, not REC UNREAD: listing marks them read, and any not handled this slot (more than 4,
     * or cut short) must be listed again next slot */
    bool listed = list_sms(s_sms_capture, sizeof(s_sms_capture));
    s_log_quiet = false;
    if (!listed) {
        if (!s_list_error_logged) {
            s_list_error_logged = true;     /* Once a power-on: the LCD-on poll runs every few seconds */
            char msg[96];
            snprintf(msg, sizeof(msg), "Could not list SMS: %.60s", s_sms_capture[0] ? s_sms_capture : "no answer");
            storage_log_debug("ERROR", msg);
        }
        return 0;
    }
    /* Once a power-on: how full the SIM's message store is. Full (M2M SIMs hold few), the network
     * can't deliver new commands; this check then empties it 4 at a time. */
    static bool s_store_logged = false;
    if (!s_store_logged && in_slot) {
        static char cpms[96];
        s_store_logged = true;
        s_log_quiet = true;
        clear_rx();
        send_raw("AT+CPMS?\r\n");
        bool got = wait_response("OK", 1500, cpms, sizeof(cpms));
        s_log_quiet = false;
        const char *c = got ? strstr(cpms, "+CPMS: ") : NULL;
        int used = -1, total = -1;
        if (c) {
            const char *q = strchr(c, ',');
            if (q) {
                used = atoi(q + 1);
                q = strchr(q + 1, ',');
                total = q ? atoi(q + 1) : -1;
            }
        }
        char msg[64];
        snprintf(msg, sizeof(msg), "SIM message store: %d of %d used", used, total);
        storage_log_debug((used >= 0 && total > 0 && used >= total) ? "ERROR" : "SMS", msg);
    }
    if (strstr(s_sms_capture, "+CMGL: ") == NULL) {
        if (in_slot) {
            storage_log_debug("SMS", "No SMS waiting");
        }
        return 0;
    }
    /* v6.9.55: more may be on their way (an SMS centre hands over its queue one at a time, seconds
     * apart): listed again until nothing new comes for SMS_QUIET_MS, so no reply goes out while
     * one is arriving (see note_sms_arrival) */
    if (strstr(s_sms_capture, "REC UNREAD")) {
        note_sms_arrival();    /* Only new ones: old ones on the SIM aren't arriving (review, build 9) */
    }
    for (int relist = 0; relist < 3 && sms_arrived_within(SMS_QUIET_MS); relist++) {
        int before = count_listed(s_sms_capture);
        if (before >= SMS_INBOX_MAX) {
            break;
        }
        wait_sms_quiet(SMS_QUIET_MS, SMS_QUIET_MAX_MS);
        hal_power_heartbeat();
        s_log_quiet = true;
        bool again = list_sms(s_sms_capture2, sizeof(s_sms_capture2));
        s_log_quiet = false;
        if (!again || count_listed(s_sms_capture2) <= before) {
            break;
        }
        memcpy(s_sms_capture, s_sms_capture2, sizeof(s_sms_capture));
        note_sms_arrival();
    }
    /* Build 10: one line per message (the whole list in one line was cut at about 300 characters, so
     * messages 3 and 4 never showed in the log; 001903, 14 Nov 16:01) */
    /* Copied out first: the replies reuse the capture buffer. Each message has its own sender. */
    int n = read_inbox(s_sms_capture);
    for (int i = 0; i < n; i++) {
        static char line[120];   /* Static: Modem task stack */
        snprintf(line, sizeof(line), "In #%d from %s at %.17s: %.60s", s_inbox[i].index, s_inbox[i].from,
                 s_inbox[i].ts, s_inbox[i].body);
        storage_log_debug("SMS", line);
    }

    /* Each deleted before it runs: a restart part way through can't run a command twice. Only the
     * ones taken: the rest wait for the next slot. */
    for (int i = 0; i < n; i++) {
        char del[24];
        snprintf(del, sizeof(del), "AT+CMGD=%d\r\n", s_inbox[i].index);
        if (!ask(del, "OK", 5000)) {
            /* 7.07: still on the SIM, so it would run again at the next check: not run until it can be deleted */
            storage_log_debug("ERROR", "SMS not deleted: not run, tried again");
            s_inbox[i].body[0] = '\0';
            s_inbox[i].from[0] = '\0';
        }
    }
    /* v6.9.55: one the network delivered again (same sender, centre stamp and text as one already
     * handled) is not answered again */
    static char seen_text[SMS_SEEN_TEXT_LEN + 8];   /* Static: Modem task stack (review, build 9) */
    if (!s_seen_loaded) {
        seen_text[0] = '\0';
        if (!storage_state_load(SMS_SEEN_FILENAME, seen_text, sizeof(seen_text))) {
            seen_text[0] = '\0';
        }
        sms_seen_parse(&s_seen, seen_text);
        /* Build 12 (review): loaded once, even with no file or card. Was set from the load result,
         * so with none it parsed an empty list at every check and forgot what this boot had seen. */
        s_seen_loaded = true;
    }
    bool seen_changed = false;
    for (int i = 0; i < n; i++) {
        hal_power_heartbeat();
        /* Build 20: a repeat of a command counts too (the centre is working through its queue) */
        s_last_check_command = s_last_check_command || sms_is_command(&s_inbox[i]);
        if (sms_seen_repeat(&s_seen, s_inbox[i].from, s_inbox[i].ts, s_inbox[i].body, &seen_changed)) {
            char msg[96];
            snprintf(msg, sizeof(msg), "Network repeat (%s, %.17s): not answered again",
                     s_inbox[i].from, s_inbox[i].ts);
            storage_log_debug("SMS", msg);
            continue;
        }
        /* Saved before it runs: a restart during the reply must not leave it unrecorded, or a
         * repeat delivery would be answered again (review, build 9) */
        if (seen_changed) {
            sms_seen_format(&s_seen, seen_text, sizeof(seen_text));
            storage_state_save(SMS_SEEN_FILENAME, seen_text);
            seen_changed = false;
        }
        if (sms_get_answered_lately(&s_inbox[i])) {
            continue;
        }
        sms_run(&s_inbox[i], telemetry);
    }
    return n;
}
