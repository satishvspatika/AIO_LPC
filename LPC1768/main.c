#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "hal_power.h"
#include "intermcu_protocol.h"
#include "telemetry_formatter.h"
#include "sim7600_driver.h"
#include "ctrl_isp.h"
#include "ui_display.h"
#include "storage_log.h"
#include "ota.h"
#include "fw_app.h"
#include "health.h"
#include "errlog.h"
#include "flash_nvram.h"
#include "flash_log.h"
#include "sms_cmd.h"
#include "user_config.h"
#include "lpc17xx_uart.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* v6.9.65: the C library's snprintf names malloc, realloc and free for a case this firmware
 * never reaches: asprintf's growing buffer (snprintf writes into a fixed buffer; sscanf is gone, 7.07). That pulled in the C library's heap and sbrk: about 650 bytes of
 * flash, and a heap nothing should use (FreeRTOS has its own). Answering "no memory" makes
 * it fail cleanly: the print stops. Nothing is ever
 * handed out, so free has nothing to do. */
struct _reent;
__attribute__((used)) void *_malloc_r(struct _reent *r, size_t n)   /* used: only the C library calls these (LTO) */
{
    (void)r; (void)n;
    return NULL;
}

__attribute__((used)) void *_realloc_r(struct _reent *r, void *p, size_t n)
{
    (void)r; (void)p; (void)n;
    return NULL;
}

__attribute__((used)) void _free_r(struct _reent *r, void *p)
{
    (void)r; (void)p;
}

/* --- Crash Recovery ---
 * A fault must never leave the unit frozen: that would lose every later 15-minute slot. Save
 * where it happened in the RTC registers (they survive a reset), restart, and log it at boot. */
#define CRASH_MAGIC 0xDEADC0DEUL
#define STACK_CRASH_MAGIC 0xDEADC0D5UL

__attribute__((used)) void hard_fault_capture(const uint32_t *frame)
{
    uint32_t pc = 0, lr = 0;
    uint32_t addr = (uint32_t)frame;

    /* The stack pointer itself may be what went wrong. Task stacks are in the heap, in AHB SRAM. */
    if ((addr >= 0x10000000UL && addr <= (0x10008000UL - 32UL)) ||
        (addr >= 0x2007C000UL && addr <= (0x20084000UL - 32UL))) {
        lr = frame[5];
        pc = frame[6];
    }
    LPC_RTC->GPREG1 = pc;
    LPC_RTC->GPREG2 = lr;
    LPC_RTC->GPREG3 = SCB->CFSR;
    LPC_RTC->GPREG0 = CRASH_MAGIC;
    NVIC_SystemReset();
}

/* The kernel calls this when a task has overrun its stack. Memory next to it may be damaged, so this
 * does nothing but note which task and restart. */
void vApplicationStackOverflowHook(xTaskHandle *pxTask, signed char *pcTaskName)
{
    (void)pxTask;
    __disable_irq();
    uint32_t name = 0;
    for (int i = 0; i < 4 && pcTaskName[i] != 0; i++) {
        name |= (uint32_t)(uint8_t)pcTaskName[i] << (i * 8);
    }
    LPC_RTC->GPREG1 = name;
    LPC_RTC->GPREG0 = STACK_CRASH_MAGIC;
    NVIC_SystemReset();
}

/* Replaces the endless loop in the startup file */
__attribute__((naked)) void HardFault_Handler(void)
{
    __asm volatile(
        "tst lr, #4            \n"
        "ite eq                \n"
        "mrseq r0, msp         \n"
        "mrsne r0, psp         \n"
        "b hard_fault_capture  \n"
    );
}

/* v6.9.55 build 13: the core sleeps whenever no task has work (the kernel's idle task calls this).
 * It ran flat out at 100 MHz for the whole time the board is on, most of which is waiting: the hold to
 * +62 s, the modem's answers, every delay. Any interrupt wakes it, the 1 ms tick at the latest, and
 * every clock, timer, UART and the watchdog keeps running in this mode, so nothing is later than
 * before. Not with a debug probe attached: the bench scripts read memory while it runs. */
void vApplicationIdleHook(void)
{
    if ((CoreDebug->DHCSR & CoreDebug_DHCSR_C_DEBUGEN_Msk) == 0) {
        __WFI();
    }
}

static uint32_t s_reset_reason; /* Set first thing in main() */

/* After a crash or watchdog restart the LPC845 is still running, but its first status frame with the
 * time comes about 1 s after this chip starts. Wait for it (2.5 s at most) so the ERROR line carries
 * the date and time, not just time since boot. Static: the main task's stack is tight. */
static void wait_for_clock(void)
{
    static telemetry_data_t t;
    for (int i = 0; i < 25; i++) {
        if (intermcu_get_telemetry(&t) && strlen(t.present_time) >= 14 && strncmp(t.present_time, "20", 2) == 0 &&
            t.present_time[2] != '0') {
            return;
        }
        vTaskDelay(100 / portTICK_RATE_MS);
    }
}

static void log_previous_crash(void)
{
    ctrl_isp_log_result();
    if ((s_reset_reason & 0x04) || LPC_RTC->GPREG0 == CRASH_MAGIC || LPC_RTC->GPREG0 == STUCK_MAGIC ||
        LPC_RTC->GPREG0 == STACK_CRASH_MAGIC) {
        wait_for_clock();
    }
    /* v6.9.60: counted for the health report (brownout alone: a power-on sets it too) */
    if (s_reset_reason & 0x04) {
        health_note_restart(true);
    } else if (LPC_RTC->GPREG0 == CRASH_MAGIC || LPC_RTC->GPREG0 == STUCK_MAGIC || LPC_RTC->GPREG0 == STACK_CRASH_MAGIC ||
               ((s_reset_reason & 0x08) && !(s_reset_reason & 0x01))) {
        health_note_restart(false);
    }
    /* The hardware watchdog leaves no note of its own: the reset reason is all there is */
    if (s_reset_reason & 0x04) {
        storage_log_debug("ERROR", "RESTARTED BY THE WATCHDOG: the disk task, which feeds it, had stopped");
    }
    if (LPC_RTC->GPREG0 == CRASH_MAGIC) {
        char msg[80];
        snprintf(msg, sizeof(msg), "RESTARTED AFTER CRASH: pc=0x%08lX lr=0x%08lX cfsr=0x%08lX",
                 (unsigned long)LPC_RTC->GPREG1, (unsigned long)LPC_RTC->GPREG2, (unsigned long)LPC_RTC->GPREG3);
        storage_log_debug("ERROR", msg);
        LPC_RTC->GPREG0 = 0;
    } else if (LPC_RTC->GPREG0 == STUCK_MAGIC) {
        static const char *const names[] = { "Main", "Ui", "Modem", "Kbd" };
        char msg[56];
        uint32_t t = LPC_RTC->GPREG1;
        snprintf(msg, sizeof(msg), "RESTARTED: task %s had stopped responding", (t < 4) ? names[t] : "?");
        storage_log_debug("ERROR", msg);
        LPC_RTC->GPREG0 = 0;
    } else if (LPC_RTC->GPREG0 == STACK_CRASH_MAGIC) {
        char msg[56];
        uint32_t n = LPC_RTC->GPREG1;
        snprintf(msg, sizeof(msg), "RESTARTED AFTER STACK OVERFLOW in task %c%c%c%c",
                 (char)n, (char)(n >> 8), (char)(n >> 16), (char)(n >> 24));
        storage_log_debug("ERROR", msg);
        LPC_RTC->GPREG0 = 0;
    }
}

static void vDisk_Task(void *pvParameters)
{
    (void)pvParameters;
    portTickType xLastWakeTime = xTaskGetTickCount();

    uint32_t tick = 0;

    for (;;) {
        storage_log_timer_step_10ms();
        storage_log_drain_step();
        if (++tick >= 100) {
            tick = 0;
            errlog_step();
            fw_app_watchdog_step();
        }
        vTaskDelayUntil(&xLastWakeTime, 10 / portTICK_RATE_MS);
    }
}

static void vUi_Task(void *pvParameters)
{
    (void)pvParameters;
    portTickType xLastWakeTime = xTaskGetTickCount();
    uint8_t sec_accum = 0;

    for (;;) {
        wd_checkin();
        if (++sec_accum >= 20) {
            sec_accum = 0;
            intermcu_tick_second();
        }

        telemetry_data_t telem;
        memset(&telem, 0, sizeof(telem));
        intermcu_get_telemetry(&telem);

        modem_status_t modem_stat;
        sim7600_get_status(&modem_stat);

        ui_display_task_step(&telem, &modem_stat);

        vTaskDelayUntil(&xLastWakeTime, 50 / portTICK_RATE_MS);
    }
}

/* --- 15-Minute Slot Scheduler ---
 * Every 15-minute slot has a unique, ever-increasing ID, so a slot still fires if the
 * exact boundary minute was missed (late boot, modem busy, previous send overran).
 * Every slot must end in one of: delivered, saved to backlog, or logged as lost. */
#define SLOT_MODEM_WAIT_SEC     120 /* How long to wait for SMS/supervisor to free the modem */
#define SLOT_MODEM_POWER_TRIES  2   /* Modem boot + network registration attempts */
#define MODEM_RAIL_OFF_SEC      3   /* 3.8V rail held off between those, so a hung modem really restarts */
#define POWER_LOSSES_SAVING     3   /* Power lost this often with no completed modem session since: low battery mode */
#define NO_NETWORK_SLOTS_BEFORE_ONE_TRY 4   /* About an hour with no network: one try per slot */
#define SLOT_SEND_BUDGET_SEC    300 /* No new send starts past this, so bad signal can't drain the battery */
#define REJECTIONS_ALLOWED      3   /* Separate slots, as a wrong clock can cause one and gets corrected */
/* 7.02 (user, 26 Nov 2026): a set-aside record gets this many more tries, in the 08:45, 09:30 and
 * 11:30 slots. Only a slot whose own record got through uses a try, so a day with no network at
 * those times costs nothing and the tries carry over to the next day. */
#define SET_ASIDE_RETRIES       2
#define NO_ANSWER_STRIKES       8   /* 7.07: a record sent but never answered, in slots where others were (as the ESP32) */
#define SET_ASIDE_RETRY_SLOT(s) ((s) == 35 || (s) == 38 || (s) == 46)   /* 08:45, 09:30, 11:30 */
#define SLOT_CLOCK_WAIT_SEC     180 /* Scheduled wake with no valid clock: give up after this */
#define SLOT_CLOCK_NO_NET_SEC   120 /* Sooner if there's no network to get the time from */

typedef enum {
    SLOT_SENT = 0,
    SLOT_BACKLOG,
    SLOT_LOST,
    SLOT_STOPPED    /* VARSHA STOP: not sent, not queued, kept on the card */
} slot_result_t;

static xTaskHandle s_ui_task, s_modem_task, s_main_task, s_disk_task;
static bool s_restart_loop = false; /* Restarted by a fault 3 times running */
static volatile int32_t s_last_slot_id = -1;
/* The main loop reads the clock and decides on a slot holding this; a time set by hand changes the
 * clock and the last slot holding it. Neither then sees half of the other's change. */
static xSemaphoreHandle s_sched_lock = NULL;
static volatile bool s_slot_armed = false;
static volatile bool s_waiting_for_clock = false;
static uint32_t s_reset_reason = 0;
static char s_slot_line[160]; /* Used by vMain_Task only */
#if (UNIT_CFG == KSNDMC_TWS)
static void limit_wind_speed(telemetry_data_t *telem);
#endif
static void sms_only_session(const telemetry_data_t *telem, int32_t slot_id);
static bool lpc845_link_alive(void);
#if (UNIT_CFG != KSNDMC_TWS)
static void keep_cum_from_dipping(telemetry_data_t *telem);
#endif

/* Parses YYYYMMDDHHMMSS. Slot ID = days since year 0 * 96 + slot of the day. */
static bool parse_slot_clock(const telemetry_data_t *t, int *out_min, int *out_sec, int32_t *out_id)
{
    const char *p = t->present_time;

    if (strlen(p) < 14 || strncmp(p, "20", 2) != 0) return false;
    for (int i = 0; i < 14; i++) {
        if (p[i] < '0' || p[i] > '9') return false;
    }

    int yr = (p[0]-'0')*1000 + (p[1]-'0')*100 + (p[2]-'0')*10 + (p[3]-'0');
    int mo = (p[4]-'0')*10 + (p[5]-'0');
    int da = (p[6]-'0')*10 + (p[7]-'0');
    int hr = (p[8]-'0')*10 + (p[9]-'0');
    int mi = (p[10]-'0')*10 + (p[11]-'0');
    int se = (p[12]-'0')*10 + (p[13]-'0');

    if (yr < 2024 || mo < 1 || mo > 12 || da < 1 || da > 31 || hr > 23 || mi > 59 || se > 59) {
        return false;
    }

    *out_min = mi;
    *out_sec = se;
    *out_id = intermcu_day_number(yr, mo, da) * 96 + (hr * 60 + mi) / 15;
    return true;
}

/* True if powering down now could lose a slot. The window before the boundary covers a
 * power-off command crossing with the LPC845's own slot wake, which it would undo. */
bool slot_scheduler_is_due(void)
{
    telemetry_data_t t;
    int min = 0, sec = 0;
    int32_t id = 0;

    if (!intermcu_get_telemetry(&t) || !parse_slot_clock(&t, &min, &sec, &id)) {
        return false;
    }
    if ((min % 15) == 14 && sec >= 55) {
        return true;
    }
    if (!s_slot_armed) {
        return (min % 15) == 0;
    }
    return id > s_last_slot_id;
}

static void format_slot_payload(char *payload, size_t size, const telemetry_data_t *telem, int csq_dbm)
{
    const char *stn_id = flash_nvram_get_station_id();

    #if (UNIT_CFG == KSNDMC_TRG)
    format_payload_ksndmc_trg(payload, size, stn_id, telem, csq_dbm);
    #elif (UNIT_CFG == BIHAR_TRG)
    format_payload_bihar_trg(payload, size, stn_id, telem, csq_dbm);
    #else
    format_payload_ksndmc_tws(payload, size, stn_id, telem, csq_dbm);
    #endif
}

static const char *slot_timestamp(const telemetry_data_t *telem)
{
    return (strlen(telem->slot_time) >= 8 && strncmp(telem->slot_time, "20", 2) == 0 && telem->slot_time[2] != '0')
           ? telem->slot_time : telem->present_time;
}

static int32_t s_archive_slot_id = 0;
static uint32_t s_last_record_seq = 0;

/* SD file for a record: DATA/<station>_<YYYYMMDD>.TXT, one per rain day (08:45 to 08:30 next
 * day) named by the date it closes on. The record text starts NN,YYYY-MM-DD,HH:MM */
static bool write_record_to_sd(const char *record)
{
    char ts[16];
    char close_date[12];
    char station[STATION_ID_MAX + 1];
    char day_file[32];

    if (strlen(record) < 19) {
        return false;
    }
    snprintf(ts, sizeof(ts), "%.4s%.2s%.2s%.2s%.2s00", record + 3, record + 8, record + 11, record + 14, record + 17);
    if (!intermcu_rain_close_date(ts, close_date, sizeof(close_date))) {
        return false;
    }
    format_station_id(station, sizeof(station), flash_nvram_get_station_id());
    snprintf(day_file, sizeof(day_file), "%s_%s", station, close_date);
#if (STATION_ID_DIGITS > 6)
    /* Up to v6.9.31 the same day file was named with the ID in 6 digits (001923_, not 00001923_):
     * on the update day, keep one file for the MET day */
    size_t extra = (size_t)(STATION_ID_DIGITS - 6);
    if (strncmp(station, "00000000", extra) == 0) {
        char old_day_file[32];
        snprintf(old_day_file, sizeof(old_day_file), "%s_%s", station + extra, close_date);
        storage_archive_adopt(day_file, old_day_file);
    }
#endif
    return storage_archive_slot(day_file, record);
}

/* Copies records the SD card doesn't have yet from flash. If there was no card, or a new one
 * is fitted, this catches it up. A limited number per slot keeps sending on time. */
#define SD_SYNC_MAX_RECORDS 96

static void sync_flash_records_to_sd(void)
{
    static bool s_sd_ok = true;
    char line[16];
    uint32_t synced = 0;

    if (storage_state_load(FLASH_SYNC_FILENAME, line, sizeof(line)) && strlen(line) >= 10) {
        synced = (uint32_t)atol(line);
    }
    if (synced > flash_log_newest_seq()) {
        synced = 0; /* Flash was erased or reflashed since this was saved */
    }

    uint32_t start = synced;
    bool ok = true;
    for (int n = 0; n < SD_SYNC_MAX_RECORDS; n++) {
        const flash_log_page_t *rec = flash_log_next_record(synced);
        if (!rec) {
            break;
        }
        if (!write_record_to_sd(rec->record)) {
            ok = false;
            break;
        }
        synced = rec->seq;
#ifdef TEST_FAULTS
        /* Bench test build only: TESTCUT.TXT holding "CUT" cuts power after the 2nd record is on the
         * card and before FLASHSYN.DAT notes it, the worst point. Marked DONE first so it cuts once. */
        if (n == 1) {
            char t[8];
            if (storage_state_load("TESTCUT.TXT", t, sizeof(t)) && strncmp(t, "CUT", 3) == 0) {
                storage_state_save("TESTCUT.TXT", "DONE\r\n");
                storage_log_debug("TEST", "Power cut mid catch-up (test)");
                vTaskDelay(1000 / portTICK_RATE_MS);
                hal_power_sleep_system();
                for (;;) {
                    vTaskDelay(100 / portTICK_RATE_MS);
                }
            }
        }
#endif
        /* Noted after every record: a power cut or restart part way through a catch-up then repeats
         * only the newest row, which storage_archive_slot recognises. Noted once at the end, every
         * row copied before the cut would be written to the card a second time. */
        snprintf(line, sizeof(line), "%010lu\r\n", (unsigned long)synced);
        storage_state_save(FLASH_SYNC_FILENAME, line);
        hal_power_heartbeat();
    }

    if (synced != start) {
        snprintf(s_slot_line, sizeof(s_slot_line), "SD card updated from flash up to record %lu", (unsigned long)synced);
        storage_log_debug("SDC", s_slot_line);
    }
    if (!ok) {
        if (s_sd_ok) {
            storage_log_debug("ERROR", storage_card_full() ? "SD card full: records are being kept in flash"
                                                           : "SD card not available: records are being kept in flash");
        }
        storage_sd_is_ok(); /* Prepares a refitted card for the next slot */
    }
    s_sd_ok = ok;
}

#if (UNIT_CFG == KSNDMC_TWS)
/* Temperature or humidity at exactly 0 is a missing reading, never a real one here. The record is sent
 * all the same, with the 0 in it (user, 2026-12-16: a missing sensor must not stop the station's data;
 * from v6.9.38 to 7.05 such a slot was skipped, and 001824 sent nothing for 8 days). As the ESP32 does. */
static bool tws_th_missing(const telemetry_data_t *telem)
{
    return telem->temp_c == 0.0f || telem->humidity_pct == 0.0f;
}

#endif

/* Keeps the record: flash always, and the SD card when there is one. payload must hold 512 bytes. */
static void archive_slot(const telemetry_data_t *telem, int csq_dbm, char *payload)
{
    /* A restart mid-slot runs the slot again. Its record is already kept, so don't store a second
     * row. It's still sent again (flash can't show whether the first send got through), but as
     * stored: the readings now may be worse than the first ones (001903, 2026-11-12 16:34: a
     * restarted CTRL gave 0 for temp/humidity/wind and the resend went out with those zeros). */
    const flash_log_page_t *newest = flash_log_newest_record();
    if (newest && newest->slot_id == s_archive_slot_id) {
        s_last_record_seq = newest->seq;
        if (newest->payload[0] != '\0' && newest->payload[0] != (char)0xFF &&
            strnlen(newest->payload, FLASH_LOG_PAYLOAD_SIZE) < FLASH_LOG_PAYLOAD_SIZE) {
            strcpy(payload, newest->payload);
            storage_log_debug("SLOT", "Slot already stored: resending stored copy");
        } else {
            storage_log_debug("SLOT", "Slot already stored: resending, no 2nd copy");
        }
        sync_flash_records_to_sd();
        return;
    }

    char record[FLASH_LOG_RECORD_SIZE];
    format_sd_record(record, sizeof(record), telem, csq_dbm);

    s_last_record_seq = flash_log_append(s_archive_slot_id, record, payload);
    if (s_last_record_seq != 0) {
        sync_flash_records_to_sd();
    } else {
        storage_log_debug("ERROR", "Could not write record to flash, trying SD card only");
        if (!write_record_to_sd(record)) {
            storage_log_debug("ERROR", "RECORD NOT STORED: flash and SD card both failed");
        }
    }
}

static slot_result_t save_slot_for_retry(const telemetry_data_t *telem, const char *payload)
{
    slot_result_t result = SLOT_BACKLOG;

    flash_log_note_delivery(s_last_record_seq, false);

    if (strlen(payload) >= 384) {
        storage_log_debug("ERROR", "Payload over 383 B: backlog copy truncated");
    }
    if (!storage_backlog_save(telem->slot_time, payload)) {
        /* No usable SD card: the record is already in flash, so queue it there */
        if (s_last_record_seq != 0 && flash_log_mark_pending(s_last_record_seq)) {
            ui_inc_backlog_count();
            storage_log_debug("BACKLOG", "SD backlog unavailable, record queued in flash");
        } else {
            storage_log_debug("ERROR", "SLOT DATA NOT QUEUED: SD and flash queue failed");
            result = SLOT_LOST;
        }
    }
    return result;
}

/* Power: GPS only runs in a slot's own modem time, and at set slots, so nothing needs storing to
 * count tries. No position: 01:00, 07:00, 13:00 and 19:00. Position saved: one check at 13:00. */
#if GPS_AUTO_SEARCH
static void __attribute__((noinline)) gps_auto_step(const telemetry_data_t *telem)
{
    int slot_of_day = (int)(s_archive_slot_id % 96);
    bool have_fix = flash_nvram_get_location(NULL, NULL);
    if (have_fix ? (slot_of_day != 52) : ((slot_of_day % 24) != 4)) {
        return;
    }
    if (telem->bat1_volt < GPS_MIN_BATTERY_V) {
        storage_log_debug("GPS", "Battery low: scheduled search skipped");
        return;
    }
    char today[12];
    snprintf(today, sizeof(today), "%.4s-%.2s-%.2s", telem->present_time, telem->present_time + 4, telem->present_time + 6);
    hal_power_heartbeat();
    sim7600_gps_update(today);
}
#endif

/* One backlog record, with one more try if the connection failed before the record went out.
 * Not after a refusal (the record is the problem), a send with no answer (the server may have it:
 * a repeat could duplicate it), a lost network or a used-up slot. 2G sometimes fails one socket
 * open straight after another and takes the next (1922, 2026-11-09): one failure used to leave
 * the rest of the backlog to the next slot. */
/* An SMS sent while the modem was off is held by the network and delivered 10-30 s after the next
 * registration. The slot used to check about 4 s after registering and power off (001903,
 * 2026-11-13 12:30: four commands waiting, "No SMS waiting"). So, on listening slots, the modem stays
 * on until SMS_LISTEN_SEC after registration, checking every 5 s; other slots don't check (v6.9.50). */
static int slot_of_day(int32_t slot_id)
{
    return (int)(slot_id % 96);
}

static bool is_listening_slot(int slot)
{
#if SMS_LISTEN_ALL_SLOTS
    (void)slot;
    return true;
#else
    /* v6.9.55 (build 8): slots named hhmm (unit's local time) */
    static const uint16_t hhmm[] = { SMS_LISTEN_SLOTS };
    for (size_t i = 0; i < sizeof(hhmm) / sizeof(hhmm[0]); i++) {
        if (slot == (hhmm[i] / 100) * 4 + (hhmm[i] % 100) / 15) {
            return true;
        }
    }
    return false;
#endif
}

static void __attribute__((noinline)) sms_listen(const telemetry_data_t *telem, portTickType registered_at,
                                                 portTickType budget_end, int slot)
{
    /* Other slots: no SMS check at all, so no extra modem time (user, 2026-11-13). In 4G-only mode
     * BSNL delivers none anyway; anything waiting on the SIM is read at the next listening slot or
     * with the LCD on. */
    if (!is_listening_slot(slot)) {
        return;
    }
    (void)registered_at;
    /* The window only with SMS_LISTEN_MIN_BUDGET_SEC of the slot's time left: the fresh registration
     * alone can take about 50 s. With less, the SIM is still read once below (a backlog that used
     * the slot's time must not keep an office command waiting another 6-18 h). */
    if ((long)(budget_end - xTaskGetTickCount()) > (long)(SMS_LISTEN_MIN_BUDGET_SEC * 1000 / portTICK_RATE_MS)) {
        /* Counted from SMS registration: in 4G-only mode (the slot's data) none is delivered at all */
#if SMS_LISTEN_ALL_SLOTS
        sim7600_prepare_sms_listen((slot % SMS_REJOIN_EVERY_SLOTS) == 0);
#else
        sim7600_prepare_sms_listen(true);
#endif
        const portTickType start = xTaskGetTickCount();
        const portTickType latest = start + (SMS_LISTEN_MAX_SEC * 1000 / portTICK_RATE_MS);
        portTickType until = start + (SMS_LISTEN_SEC * 1000 / portTICK_RATE_MS);
        while ((long)(until - xTaskGetTickCount()) > 0 && (long)(budget_end - xTaskGetTickCount()) > 0) {
            /* An SMS centre hands queued messages over one at a time, seconds apart: each one taken
             * keeps the window open SMS_LISTEN_MORE_SEC more (001903, 13 Nov: of 4 queued Jio
             * commands one came per window) */
            /* Build 20: only a command does. 1922, 17 Nov 05:31: a promotional SMS kept the unit
             * on 60 s more. */
            if (sim7600_check_incoming_sms(telem, false) > 0 && sim7600_last_sms_check_had_command()) {
                portTickType more = xTaskGetTickCount() + (SMS_LISTEN_MORE_SEC * 1000 / portTICK_RATE_MS);
                if ((long)(more - until) > 0) {
                    until = ((long)(more - latest) > 0) ? latest : more;
                }
            }
            hal_power_heartbeat();
            vTaskDelay(5000 / portTICK_RATE_MS);
        }
    }
    /* Build 14: one that came while this check's replies went out is read now too, not left on the
     * SIM for the next listening slot (14 Nov 16:05:33: one arrived during a reply, the unit switched
     * off 21 s later without reading it). Twice at most, and not past the slot's time. */
    int taken = sim7600_check_incoming_sms(telem, true);
    for (int extra = 0; taken > 0 && extra < 2 && (long)(budget_end - xTaskGetTickCount()) > 0; extra++) {
        hal_power_heartbeat();
        taken = sim7600_check_incoming_sms(telem, false);
    }
}

/* Server 2 (v6.9.41, set by SMS): mode 0 server 1 only, 1 server 2 only (live and backlog), 2 both
 * (server 2 gets one copy of the live record; the backlog stays with server 1, so a dead server 2
 * never holds anything up). Same payload; its key replaced when server 2 has its own. */
static http_endpoint_t s_server2;
static remote_settings_t s_remote;
static char s_keyed_payload[512];
static char s_server2_copy[400];

static const http_endpoint_t *slot_endpoint(void)
{
    const http_endpoint_t *base = telemetry_get_endpoint(UNIT_CFG);
    flash_nvram_get_remote(&s_remote);
    s_server2 = *base;
    s_server2.domain = s_remote.s2_host;
    s_server2.ip = s_remote.s2_host;
    s_server2.path = s_remote.s2_path;
    s_server2.port = s_remote.s2_port ? s_remote.s2_port : 80;
    if (s_remote.s2_key[0]) {
        s_server2.api_key = s_remote.s2_key;
    }
    if (s_remote.server_mode == 1 && s_remote.s2_host[0]) {
        storage_log_debug("HTTP", "Server mode 1: sending to server 2 only");
        return &s_server2;
    }
    return base;
}

static bool post_to(const http_endpoint_t *endpoint, const char *payload, int route)
{
    if (endpoint == &s_server2 && s_remote.s2_key[0] &&
        sms_payload_with_key(payload, s_remote.s2_key, s_keyed_payload, sizeof(s_keyed_payload))) {
        payload = s_keyed_payload;
    }
    return sim7600_http_post_once(endpoint, payload, route);
}

/* Mode 2: one copy of this slot's record to server 2, after everything for server 1. Its clock isn't
 * used (server 1 is the reference), and its result changes nothing for server 1's records. */
static void __attribute__((noinline)) copy_to_server2(portTickType budget_end)
{
    if (s_remote.server_mode != 2 || !s_remote.s2_host[0] || !s_server2_copy[0]) {
        return;
    }
    if ((long)(budget_end - xTaskGetTickCount()) <= 0 || !sim7600_still_registered()) {
        storage_log_debug("HTTP", "Server 2 copy skipped: no time or network left");
        return;
    }
    vTaskDelay(3000 / portTICK_RATE_MS);    /* Carrier NAT gap between sockets */
    hal_power_heartbeat();
    sim7600_set_server_clock_sync(false);
    bool ok = post_to(&s_server2, s_server2_copy, 0);
    sim7600_set_server_clock_sync(true);
    storage_log_debug(ok ? "HTTP" : "ERROR", ok ? "Server 2 copy delivered" : "Server 2 copy not delivered (not kept for later)");
}

#if OTA_REACH_TEST
/* Bench only: can this SIM reach our own servers (an M2M SIM may be limited to approved addresses)?
 * One small POST to each, after everything for the data server, sent as the server 2 copy is: no
 * clock use, nothing kept, no effect on the slot's result. Any answer at all (a 404 too) means
 * reached; the server's access log shows the request. */
static void __attribute__((noinline)) reach_test(portTickType budget_end)
{
    static const http_endpoint_t targets[2] = {
        { "187.127.175.183", "187.127.175.183", "/lpc-reach", 80, "", FORMAT_URL_ENCODED },     /* Hostinger, by address */
        { "devhlt.spatika.net", "75.119.148.192", "/lpc-reach", 80, "", FORMAT_URL_ENCODED }    /* Contabo, by name */
    };
    static char body[48];
    static char line[96];
    snprintf(body, sizeof(body), "id=%.12s&fw=%s", flash_nvram_get_station_id(), UNIT_NAME);
    sim7600_set_server_clock_sync(false);
    for (int i = 0; i < 2; i++) {
        if ((long)(budget_end - xTaskGetTickCount()) <= 0 || !sim7600_still_registered()) {
            storage_log_debug("REACH", "Reach test skipped: no time or network left");
            break;
        }
        vTaskDelay(3000 / portTICK_RATE_MS);    /* Carrier NAT gap between sockets */
        hal_power_heartbeat();
        bool ok = sim7600_http_post_once(&targets[i], body, 0);
        snprintf(line, sizeof(line), "Reach test %s: %s", targets[i].domain,
                 (ok || sim7600_post_answered()) ? "REACHED (the server answered)" :
                 sim7600_post_unanswered() ? "CONNECTED, NO ANSWER" : "NOT REACHED (could not connect)");
        storage_log_debug("REACH", line);
    }
    sim7600_set_server_clock_sync(true);
}
#endif

static bool post_backlog_record(const http_endpoint_t *endpoint, const char *payload, int route, portTickType budget_end)
{
    if (post_to(endpoint, payload, route)) {
        return true;
    }
    if (sim7600_post_rejected() || sim7600_post_answered() || sim7600_post_unanswered() ||
        !sim7600_still_registered() || (long)(budget_end - xTaskGetTickCount()) <= 0) {
        return false;
    }
    storage_log_debug("BACKLOG", "Backlog send failed: retry in 3s");
    hal_power_heartbeat();
    vTaskDelay(3000 / portTICK_RATE_MS);
    return post_to(endpoint, payload, route);
}

/* ERASE DATA: the keypad's, and VARSHA ERASE_DATA <ID> by SMS (v6.9.48) */
void data_erase_all(void)
{
    intermcu_reset_cumulative_rain();
    storage_backlog_clear_all();
    flash_log_erase_all();
    storage_state_delete(LAST_LOGGED_FILENAME);
    flash_nvram_note_last_logged("NO DATA YET");
}

/* By SMS the erase waits for the slot to finish and be recorded: erased part way through, the slot
 * would rebuild what was just wiped. With no slot running it is done at once. */
static volatile bool s_erase_requested = false;
static volatile bool s_erasing = false;     /* From taking the request to the end of the erase */

void data_erase_request(void)
{
    s_erase_requested = true;
}

/* True: the data was erased */
static bool do_requested_erase(void)
{
    /* Taken and cleared in one step: the UI task (before a sleep) and this task can both get here */
    taskENTER_CRITICAL();
    bool asked = s_erase_requested;
    s_erase_requested = false;
    s_erasing = asked;      /* The UI holds its power save until the erase is over (review, v6.9.53) */
    taskEXIT_CRITICAL();
    if (!asked) {
        return false;
    }
    /* The erase restarts CTRL's rain total too: with CTRL silent that would be lost, and its old
     * total would come back on the next record without the records behind it (review, v6.9.50) */
    if (!lpc845_link_alive()) {
        storage_log_debug("ERROR", "ERASE_DATA not done: CTRL silent, send again");
        s_erasing = false;
        return false;
    }
    storage_log_debug("ERROR", "All data erased (VARSHA ERASE_DATA)");
    data_erase_all();
    s_erasing = false;
    return true;
}

/* The UI holds its power save while this is set, so an erase asked with the LCD on isn't dropped
 * with the RAM flag; the main task does it (review, v6.9.50/52) */
bool data_erase_pending(void)
{
    return s_erase_requested || s_erasing;
}

/* VARSHA STOP (v6.9.48, user: junk values from a unit): no HTTP sends at all, nothing queued for
 * later, so nothing of that time is ever sent. The record is still written to the card to look at, and
 * the modem still comes on and listens, so VARSHA RESUME and the GET commands keep working. */
static bool sending_stopped(void)
{
    flash_nvram_get_remote(&s_remote);
    return s_remote.sending_stopped != 0;
}

static void __attribute__((noinline)) keep_stopped_record(const telemetry_data_t *telem, int csq_dbm)
{
    /* Flash as well as the card (review, v6.9.50): the flash log is what names the last slot when
     * there is no card, so without it a RESUME would gap-fill, and send, the whole stopped time.
     * No payload is stored and no delivery noted, so nothing here is ever queued or sent. */
    const flash_log_page_t *newest = flash_log_newest_record();
    if (!newest || newest->slot_id != s_archive_slot_id) {
        char record[FLASH_LOG_RECORD_SIZE];
        format_sd_record(record, sizeof(record), telem, csq_dbm);
        s_last_record_seq = flash_log_append(s_archive_slot_id, record, "");
        if (s_last_record_seq == 0 && !write_record_to_sd(record)) {
            storage_log_debug("ERROR", "RECORD NOT STORED: flash and SD card both failed");
        }
    }
    sync_flash_records_to_sd();
    storage_log_debug("SLOT", "Sending stopped: record kept only");
}

/* 7.07, low battery. A battery too weak for the modem (2 A bursts) drops out with it; the supply recovers, the
 * unit starts, switches the modem on and drops out again, round and round (1922, 2026-11-08). No voltage is looked at
 * (user, 20 Dec 2026: no battery check on sending, SMS or updates): only power really lost counts. After
 * POWER_LOSSES_SAVING in a row the records are kept with the modem off and it is tried once an hour; the first
 * modem session that ends with the power still there puts everything back to normal, and the backlog follows. */
static int s_power_losses = 0;          /* In a row, kept in the flash log */
static bool s_power_saving = false;     /* This wake: no modem for the slot */
static bool s_power_lost_now = false;   /* This start is itself one after a power loss */

/* POWER_RULE_BEGIN */
/* The CTRL started because the supply came back (wake B; its reset was a power-on or brown-out) and this board with
 * it, or only this board's supply dipped (brown-out without a power-on). A CTRL or main restart for any other
 * reason (update, fault, watchdog) is not one. */
static bool power_was_lost(char ctrl_wake, int ctrl_reset, uint32_t own_reset)
{
    return (ctrl_wake == 'B' && ctrl_reset > 0 && (ctrl_reset & 0x09) != 0 && (own_reset & 0x01) != 0) ||
           (own_reset & 0x09) == 0x08;
}

/* K: someone pressed DSP, so the modem works as always */
static bool power_saving(int losses, char ctrl_wake, bool lost_now, int slot)
{
    return losses >= POWER_LOSSES_SAVING && ctrl_wake != 'K' && (lost_now || (slot % 4) != 0);
}
/* POWER_RULE_END */

static bool power_saving_now(void)
{
    return s_power_saving && !ui_is_operator_touched();
}

/* Once a start, as soon as the CTRL has said why it woke this board */
static void __attribute__((noinline)) power_check(int slot)
{
    char wake = '?';
    int ctrl_reset = -1;
    intermcu_get_845_wake(&wake, &ctrl_reset);
    s_power_lost_now = power_was_lost(wake, ctrl_reset, s_reset_reason);
    if (s_power_lost_now) {
        flash_log_note_power(false);
    }
    s_power_losses = flash_log_power_losses();
    s_power_saving = power_saving(s_power_losses, wake, s_power_lost_now, slot);
    if (s_power_lost_now && s_power_saving) {
        storage_log_debug("ERROR", "Power lost again and again: modem once an hour until it holds");
    }
    if (power_saving_now() && sim7600_acquire(5000)) {
        sim7600_rail_cut();
        sim7600_release();
    }
}

/* A modem session is over and the power is still there */
static void power_held(void)
{
    if (s_power_losses > 0 && flash_log_note_power(true)) {
        s_power_losses = 0;
        s_power_saving = false;
    }
}

static slot_result_t execute_slot_transmission(telemetry_data_t *telem, int *out_attempts, int *out_csq, const char **out_reason)
{
    char payload[512] = "";
    slot_result_t result;

    *out_attempts = 0;
    *out_csq = -113;

    /* VARSHA STOP: the record is kept and nothing is sent. The modem comes on only on listening slots,
     * for SMS (so RESUME gets through), not on every slot (review, v6.9.50) */
    if (sending_stopped()) {
        keep_stopped_record(telem, -113);
        *out_reason = "STOPPED_BY_SMS";
        sms_only_session(telem, s_archive_slot_id);
        return SLOT_STOPPED;
    }

    if (s_power_losses > 1) {
        /* Stored before the modem comes on, which may take the power with it: the rain of this slot is kept. Not
         * after a single loss (a battery changed): the record says -113, as the signal is not known yet. */
        format_slot_payload(payload, sizeof(payload), telem, -113);
        archive_slot(telem, -113, payload);
        if (power_saving_now()) {
            *out_reason = "LOW_BATTERY";
#if ENABLE_OTA
            ota_slot_no_network();
#endif
            return save_slot_for_retry(telem, payload);
        }
    }

    /* An SMS or the modem supervisor may hold the modem: wait instead of dropping the slot */
    bool acquired = false;
    for (int waited = 0; waited < SLOT_MODEM_WAIT_SEC && !acquired; waited += 5) {
        acquired = sim7600_acquire(5000);
        if (!acquired) {
            storage_log_debug("MODEM", "Modem busy, slot transmission waiting...");
        }
    }
    if (!acquired) {
        storage_log_debug("ERROR", "Modem stayed busy for 120s: saving slot to backlog");
        format_slot_payload(payload, sizeof(payload), telem, -113);
        archive_slot(telem, -113, payload);
        *out_reason = "MODEM_BUSY";
        return save_slot_for_retry(telem, payload);
    }

    /* A cancelled SMS must not abort this slot's modem power-on */
    sim7600_clear_cancel();

    storage_log_debug("MODEM", "SIM7600 slot transmission starting...");

    /* Worked out from the records, so it survives the power-off between slots with no extra writes */
    const portTickType budget_end = xTaskGetTickCount() + (SLOT_SEND_BUDGET_SEC * 1000 / portTICK_RATE_MS);
    #define SLOT_BUDGET_LEFT() ((long)(budget_end - xTaskGetTickCount()) > 0)
    const int power_tries = (flash_log_no_network_run(NO_NETWORK_SLOTS_BEFORE_ONE_TRY) >= NO_NETWORK_SLOTS_BEFORE_ONE_TRY)
                            ? 1 : SLOT_MODEM_POWER_TRIES;

    bool modem_up = false;
    for (int attempt = 1; attempt <= power_tries && !modem_up && SLOT_BUDGET_LEFT(); attempt++) {
        hal_power_heartbeat();
        modem_up = sim7600_power_on();
        if (!modem_up) {
            snprintf(s_slot_line, sizeof(s_slot_line), "Modem power-on/registration failed (try %d/%d)", attempt, SLOT_MODEM_POWER_TRIES);
            storage_log_debug("MODEM", s_slot_line);
            /* A second try can't find a SIM that isn't there. Each slot still checks afresh. */
            if (sim7600_sim_missing()) {
                break;
            }
            if (attempt < power_tries) {
                sim7600_power_off();
                /* A hung modem only restarts if its 3.8V rail is really off for a while: switched
                 * straight back on, the supply barely dips */
                for (int w = 0; w < MODEM_RAIL_OFF_SEC; w++) {
                    wd_checkin();
                    vTaskDelay(1000 / portTICK_RATE_MS);
                }
            }
        }
    }

    if (modem_up) {
        const portTickType registered_at = xTaskGetTickCount();
        modem_status_t status;
        sim7600_get_status(&status);
        *out_csq = status.csq_dbm;

        /* Format HTTP payload based on active configuration */
        format_slot_payload(payload, sizeof(payload), telem, status.csq_dbm);

        /* ESP32 flow: the record is on the card before any attempt to send it */
        archive_slot(telem, status.csq_dbm, payload);

        const http_endpoint_t *endpoint = slot_endpoint();
        /* Kept for server 2 (mode 2): this buffer carries the backlog records later */
        s_server2_copy[0] = '\0';
        if (strlen(payload) < sizeof(s_server2_copy)) {
            strcpy(s_server2_copy, payload);
        }

        snprintf(s_slot_line, sizeof(s_slot_line), "Endpoint: %s:%d%s", endpoint->ip, endpoint->port, endpoint->path);
        storage_log_debug("HTTP", s_slot_line);
        storage_log_debug("HTTP_POST", payload);

        /* This slot's record: 3 tries in all, one by each route. The route that worked
         * then carries the backlog. */
        bool post_ok = false;
        int good_route = 0;
        const char *fail_reason = "HTTP_FAILED";
        for (int attempt = 1; attempt <= 3; attempt++) {
            char att_msg[48];
            snprintf(att_msg, sizeof(att_msg), "HTTP Post Attempt %d/3...", attempt);
            storage_log_debug("HTTP", att_msg);
            *out_attempts = attempt;
            hal_power_heartbeat();

            post_ok = post_to(endpoint, payload, attempt - 1);
            if (post_ok) {
                good_route = attempt - 1;
                storage_log_debug("HTTP", "Transmission succeeded (200 OK)!");
                break;
            }
            if (sim7600_post_unanswered()) {
                storage_log_debug("HTTP", "Sent, no answer: kept for next slot");
                break;
            }
            /* Signal gone since registering, or too long already: it's saved below either way */
            if (!SLOT_BUDGET_LEFT()) {
                storage_log_debug("HTTP", "Send time used up: kept for next slot");
                fail_reason = "TIME_LIMIT";
                break;
            }
            if (!sim7600_post_rejected() && !sim7600_still_registered()) {
                storage_log_debug("HTTP", "Network lost: kept for next slot");
                fail_reason = "NET_LOST";
                break;
            }
            if (attempt < 3) {
                storage_log_debug("HTTP", "Attempt failed, waiting 3s before the next try...");
                vTaskDelay(3000 / portTICK_RATE_MS);
            }
        }

        /* Teaches the radio mode choice: a send lost to the network counts against the mode it used, a
         * server refusal doesn't */
        sim7600_note_slot_delivery(post_ok, !post_ok && !sim7600_post_rejected());

        if (post_ok) {
            result = SLOT_SENT;
            /* In SLOTS.CSV, so a card shows at a glance which route each slot used */
            static const char *const ok_reasons[] = { "OK_NAME", "OK_IP", "OK_MODEM_HTTP" };
            *out_reason = ok_reasons[good_route];

            /* Last Logged: the flash log holds this for good, LASTLOG.DAT is a readable copy */
            flash_log_note_delivery(s_last_record_seq, true);
            /* 7.07: with no card nothing else says that it went: see queue_unfinished_slot and slot_finished */
            if (!storage_sd_is_ok()) {
                flash_log_mark_sent(s_last_record_seq);
            }
            const char *ts = slot_timestamp(telem);
            char last_log_ts[20] = "";
            if (strlen(ts) >= 12) {
                snprintf(last_log_ts, sizeof(last_log_ts), "%.2s-%.2s-%.4s %.2s:%.2s",
                         ts + 6, ts + 4, ts,
                         ts + 8, ts + 10);
            }
            if (last_log_ts[0] != '\0') {
                /* Fixed length: the file is overwritten in place */
                snprintf(s_slot_line, sizeof(s_slot_line), "%-19s\r\n", last_log_ts);
                flash_nvram_note_last_logged(last_log_ts);
                if (!storage_state_save(LAST_LOGGED_FILENAME, s_slot_line)) {
                    storage_log_debug("ERROR", "Could not save Last Logged time to SD card");
                }
            }

            /* Current slot succeeded: up to 15 backlog records, one try each */
            uint8_t backlogs_sent = 0;
            uint32_t bk_offset = 0;
            bool bk_failed = false;
            /* 7.02: the scan goes on from the record just tried. From 0 every time, a refused record
             * stopped the loop (it came first again), and the file's sent entries, kept until all are
             * sent, were read again for every record: after a long outage that used up the slot. */
            uint32_t bk_scan = 0;
            uint8_t bk_tries = 0;
            /* 7.07: a record that went out and got no answer stopped the backlog, in every slot for good when it is
             * the record that breaks the connection. Now the next one is tried: answered, the first gets a strike
             * (set aside at NO_ANSWER_STRIKES); not answered either, it is the network and the backlog stops. */
            uint32_t bk_silent = UINT32_MAX;

            /* This slot is archived, so its payload buffer can carry the backlog records */
            while (backlogs_sent < 15 && bk_tries < 20 && SLOT_BUDGET_LEFT() &&
                   storage_backlog_get_next_unsent(bk_scan, &bk_offset, payload, 384)) {
                bk_tries++;
                bk_scan = bk_offset + STORAGE_BACKLOG_ENTRY_SIZE;
                char bk_msg[64];
                snprintf(bk_msg, sizeof(bk_msg), "Sending Backlog #%d (offset %u)...", backlogs_sent + 1, (unsigned int)bk_offset);
                storage_log_debug("BACKLOG", bk_msg);
                hal_power_heartbeat();

                /* Carrier NAT needs this gap after a socket closes before opening the next */
                vTaskDelay(3000 / portTICK_RATE_MS);

                bool bk_ok = post_backlog_record(endpoint, payload, good_route, budget_end);

                if (!bk_ok && sim7600_post_unanswered() && bk_silent == UINT32_MAX) {
                    storage_log_debug("BACKLOG", "No answer to this backlog record: trying the next one");
                    bk_silent = bk_offset;
                    continue;
                }
                if (bk_ok) {
                    storage_log_debug("BACKLOG", "Backlog delivered OK, marking SENT");
                    /* Unmarked, it would be picked and sent again straight away */
                    if (!storage_backlog_mark_sent(bk_offset)) {
                        storage_log_debug("ERROR", "Backlog mark-sent failed: backlog stopped");
                        bk_failed = true;
                        break;
                    }
                    backlogs_sent++;
                } else if (sim7600_post_rejected() || sim7600_post_answered()) {
                    /* This slot's own record was just accepted, so the server is working and it's this record.
                     * 7.02: any answer that isn't a success counts (HTTP 400/500, "duplicate", an error page):
                     * as a plain failure it stopped the backlog at this record in every slot, never set
                     * aside, and nothing behind it was ever sent. The next record is tried now. */
                    if (storage_backlog_note_rejected(bk_offset, REJECTIONS_ALLOWED, payload)) {
                        storage_log_debug("ERROR", "Backlog record refused 3 times: moved to " REJECTED_FILENAME);
                    } else {
                        storage_log_debug("BACKLOG", "Backlog record refused: trying it again next slot");
                    }
                } else {
                    storage_log_debug("BACKLOG", "Backlog transmission failed! Aborting backlog cycle.");
                    bk_failed = true;
                    break;
                }
            }

            /* bk_failed: the next one had no answer either, or a mark failed. Nothing sent or answered after it
             * (it was the last): this slot's own record got through, so it counts. */
            if (bk_silent != UINT32_MAX && !bk_failed && storage_backlog_get_next_unsent(bk_silent, &bk_offset, payload, 384) &&
                bk_offset == bk_silent && storage_backlog_note_rejected(bk_silent, NO_ANSWER_STRIKES, payload)) {
                storage_log_debug("ERROR", "Backlog record never answered: moved to " REJECTED_FILENAME);
            }

            /* 7.02: then, at 08:45 / 09:30 / 11:30, the records set aside after 3 refusals, within
             * the same limits. A delivery or a final refusal is noted in REJECTED.TXT. */
            if (!bk_failed && SET_ASIDE_RETRY_SLOT(slot_of_day(s_archive_slot_id))) {
                bk_scan = 0;
                while (backlogs_sent < 15 && bk_tries < 20 && SLOT_BUDGET_LEFT() &&
                       storage_backlog_get_next_set_aside(bk_scan, &bk_offset, payload, 384)) {
                    bk_tries++;
                    bk_scan = bk_offset + STORAGE_BACKLOG_ENTRY_SIZE;
                    storage_log_debug("BACKLOG", "Retrying a set-aside record");
                    hal_power_heartbeat();
                    vTaskDelay(3000 / portTICK_RATE_MS);
                    if (post_backlog_record(endpoint, payload, good_route, budget_end)) {
                        if (!storage_backlog_mark_set_aside_delivered(bk_offset)) {
                            storage_log_debug("ERROR", "Set-aside mark failed: retries stopped");
                            bk_failed = true;
                            break;
                        }
                        storage_log_debug("BACKLOG", "Set-aside record delivered on retry");
                        backlogs_sent++;
                    } else if (sim7600_post_rejected() || sim7600_post_answered() || sim7600_post_unanswered()) {
                        if (storage_backlog_note_set_aside_refused(bk_offset, REJECTIONS_ALLOWED, SET_ASIDE_RETRIES)) {
                            storage_log_debug("ERROR", "Set-aside record refused at its last retry: final in " REJECTED_FILENAME);
                        } else {
                            storage_log_debug("BACKLOG", "Set-aside record refused: one more retry left");
                        }
                    } else {
                        storage_log_debug("BACKLOG", "Set-aside retry not sent (network): kept for the next retry slot");
                        bk_failed = true;
                        break;
                    }
                }
            }
            storage_backlog_cleanup_if_all_sent();

            /* A card that has failed took its queue with it: flash knows what those outages left */
            if (flash_log_outage_unsettled() && !storage_sd_is_ok()) {
                uint32_t adopted = flash_log_adopt_undelivered();
                for (uint32_t i = 0; i < adopted; i++) {
                    ui_inc_backlog_count();
                }
                snprintf(s_slot_line, sizeof(s_slot_line), "No SD card: %lu unsent records queued from flash", (unsigned long)adopted);
                storage_log_debug("BACKLOG", s_slot_line);
            }

            /* Then anything queued in flash while there was no SD card, within the same limit */
            uint32_t flash_seq = 0;
            while (!bk_failed && backlogs_sent < 15 && SLOT_BUDGET_LEFT() && flash_log_next_pending(&flash_seq, payload, 384)) {
                hal_power_heartbeat();
                vTaskDelay(3000 / portTICK_RATE_MS);

                if (post_backlog_record(endpoint, payload, good_route, budget_end)) {
                    storage_log_debug("BACKLOG", "Flash backlog record delivered OK");
                    if (!flash_log_mark_sent(flash_seq)) {
                        /* 7.06: unmarked, it was picked and sent again at once, up to 15 times a slot */
                        storage_log_debug("ERROR", "Flash backlog mark-sent failed: backlog stopped");
                        bk_failed = true;
                        break;
                    }
                    ui_dec_backlog_count();
                    backlogs_sent++;
                } else if (sim7600_post_rejected() || sim7600_post_answered()) {   /* 7.02: as above */
                    if (flash_log_note_rejected(flash_seq, REJECTIONS_ALLOWED)) {
                        storage_log_debug("ERROR", "Flash backlog refused 3x: set aside");
                        storage_append_stamped(REJECTED_FILENAME, payload);
                        ui_dec_backlog_count();
                    } else {
                        storage_log_debug("BACKLOG", "Flash backlog refused: next slot");
                        bk_failed = true;
                    }
                } else if (sim7600_post_unanswered() && flash_log_note_rejected(flash_seq, NO_ANSWER_STRIKES)) {
                    storage_log_debug("ERROR", "Flash backlog record never answered: set aside");    /* 7.07 */
                    storage_append_stamped(REJECTED_FILENAME, payload);
                    ui_dec_backlog_count();
                } else {
                    storage_log_debug("BACKLOG", "Flash backlog transmission failed, aborting");
                    bk_failed = true;
                }
            }

            /* All delivered: a card lost from now on has nothing to take with it */
            if (!bk_failed && SLOT_BUDGET_LEFT() && flash_log_outage_unsettled() && storage_sd_is_ok()) {
                uint32_t left;
                bool aside;
                /* 7.06: only from a card read to the end; a read fault is not an empty queue */
                if (storage_backlog_scan(&left, &aside) && left == 0) {
                    flash_log_note_drained();
                }
            }
        } else {
            storage_log_debug("HTTP", "Not delivered: saving slot as pending backlog.");
            *out_reason = sim7600_post_unanswered() ? "NO_REPLY" : fail_reason;
            result = save_slot_for_retry(telem, payload);
        }

        copy_to_server2(budget_end);
#if OTA_REACH_TEST
        reach_test(budget_end);
#endif

        /* The record has gone out, so this can't delay it */
#if GPS_AUTO_SEARCH
        if (SLOT_BUDGET_LEFT()) {
            gps_auto_step(telem);
        }
#endif

        /* Check and process incoming operator SMS */
        sms_listen(telem, registered_at, budget_end, slot_of_day(s_archive_slot_id));

#if ENABLE_OTA
        /* Last of all, and only once this slot's record is with the server */
        if (result == SLOT_SENT || sim7600_still_registered()) {
            ota_hourly_step(slot_of_day(s_archive_slot_id), result == SLOT_SENT);
        }
        if (result == SLOT_SENT) {
            ota_slot_step(slot_of_day(s_archive_slot_id));
        }
#endif
    } else {
        storage_log_debug("MODEM", "No network after all tries: to backlog");
        format_slot_payload(payload, sizeof(payload), telem, -113);
        archive_slot(telem, -113, payload);
        *out_reason = "NO_NETWORK";
#if ENABLE_OTA
        if (sim7600_modem_answered()) {     /* 7.07: a modem that says nothing may be the new firmware's fault */
            ota_slot_no_network();
        }
#endif
        result = save_slot_for_retry(telem, payload);
    }

    power_held();
    sim7600_release();
    return result;
}

/* --- Missed Slots ---
 * The LPC1768 keeps the last completed slot on SD. If slots were missed, it asks the always-on
 * LPC845 for its stored samples and queues them as backlog records, so the server gets the
 * measured values. They carry the ESP32's gap-filled signal marker. */
#define SIGNAL_GAP_FILLED       (-104)
#define SIGNAL_OFF_FILLED_TODAY (-112)  /* ESP32 marker: not measured, this rain day */
#define SIGNAL_OFF_FILLED_PAST  (-110)  /* ESP32 marker: not measured, closing an earlier rain day */
#define GAP_MAX_SLOTS           (3 * 96)    /* The LPC845 keeps 3 rain days */
#define GAP_REPLY_WAIT_MS       3000

static void step_back_days(int *yr, int *mo, int *da, int days)
{
    static const int month_days[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    while (days-- > 0) {
        if (--(*da) < 1) {
            if (--(*mo) < 1) {
                *mo = 12;
                (*yr)--;
            }
            *da = (*mo == 2 && (*yr % 4) == 0) ? 29 : month_days[*mo];
        }
    }
}

/* The newest record, as a source for this rain day's total: none if it is from before the rain
 * total was last restarted by hand (SET DATE/TIME). A mark above the newest seq is from before an
 * Erase Data that missed clearing it, and is ignored. */
static const flash_log_page_t *newest_record_for_rain(void)
{
    const flash_log_page_t *rec = flash_log_newest_record();
    uint32_t reset_seq = flash_nvram_get_rain_reset_seq();
    if (rec && reset_seq != 0 && reset_seq <= flash_log_newest_seq() && rec->seq <= reset_seq) {
        return NULL;
    }
    return rec;
}

static void save_last_slot(int32_t slot_id)
{
    char line[16];
    snprintf(line, sizeof(line), "%010ld\r\n", (long)slot_id);
    if (!storage_state_save(LAST_SLOT_FILENAME, line)) {
        storage_log_debug("ERROR", "Could not save last slot to SD card");
    }
}

/* MENU > SET DATE/TIME (v6.9.34). The scheduler waits for the next boundary of the new time, so the
 * jump is neither run as a slot at once nor gap-filled. With restart_rain (7.02: only when the new
 * time is in another rain day than the clock it corrects, or that clock had no valid time) the time
 * starts afresh: the LPC845's rain-day total restarts at 0 and records made before no longer carry
 * CUM_RF forward (never-dip rule, restore after an LPC845 restart, gap fill). Without it the day's
 * total is kept, as a server or SMS correction does. Called from the UI task while no slot is running
 * or due. Returns the newest flash-log seq. */
uint32_t clock_set_by_hand(const char *ts14, bool restart_rain)
{
    static telemetry_data_t t;          /* UI task stack is short: not on it */
    int min = 0, sec = 0;
    int32_t id = 0;
    int32_t done = -1;

    /* The scheduler's last slot from the new time itself. As when it arms: set on a boundary
     * minute, that slot is due now. */
    memset(&t, 0, sizeof(t));
    strncpy(t.present_time, ts14, sizeof(t.present_time) - 1);
    if (parse_slot_clock(&t, &min, &sec, &id)) {
        done = ((min % 15) == 0) ? (id - 1) : id;
    }

    /* The clock copy and the last slot change together: the main task never pairs the new time with
     * the old last slot or the other way round, which would run a slot at once */
    xSemaphoreTake(s_sched_lock, portMAX_DELAY);
    hal_power_sync_rtc(ts14);           /* $S, then $R: the LPC845 runs them in order */
    intermcu_update_time(ts14);
    if (done >= 0) {
        s_last_slot_id = done;
        s_slot_armed = true;
    }
    xSemaphoreGive(s_sched_lock);
    /* The CTRL ignores a command that arrives while it is still decoding the previous one: $R right
     * after $S was lost if it was busy reading a sensor (about 100 ms; review, v6.9.51) */
    uint32_t seq = flash_log_newest_seq();
    if (restart_rain) {
        vTaskDelay(300 / portTICK_RATE_MS);
        intermcu_reset_cumulative_rain();
        if (seq != 0 && !flash_nvram_set_rain_reset_seq(seq)) {
            storage_log_debug("ERROR", "Rain total restart could not be saved to flash");
        }
    }
    if (done >= 0) {
        save_last_slot(done);
    }
    return seq;
}

/* This very slot already finished: the card says so (LASTSLOT.DAT is written at the end of a slot, before
 * an OTA install restarts the unit), or with no card the sent mark made just before that restart (7.07;
 * 001961, 19 Dec 2026: 17:00 sent twice). A record in flash alone says nothing: one from a run cut off
 * mid-send must still go out, and that re-run is what sends it. */
static bool slot_finished(int32_t slot_id)
{
    char line[16];
    if (flash_log_slot_marked_sent(slot_id)) {
        return true;
    }
    return storage_state_load(LAST_SLOT_FILENAME, line, sizeof(line)) && strlen(line) >= 10 &&
           (int32_t)atol(line) == slot_id;
}

static int32_t load_last_slot(void)
{
    /* The newer of the two: with the card out, slots still reach flash but not this file */
    int32_t last = flash_log_newest_slot();
    char line[16];
    if (storage_state_load(LAST_SLOT_FILENAME, line, sizeof(line)) && strlen(line) >= 10) {
        int32_t on_card = atol(line);
        if (on_card > last) {
            last = on_card;
        }
    }
    return last;
}

/* Power lost after a slot's record was stored but before the slot finished (during the modem's send,
 * the likeliest moment for a weak battery to drop out) left it neither sent nor queued, so the server
 * never got it: 1922's 12:30 record in the power-cut test, 2026-11-09. The card's LASTSLOT.DAT says
 * which slot last finished; a newer record means its slot didn't, so it's queued now. Judged only
 * when the card already held that record (FLASHSYN.DAT): a slot run with the card out can't note
 * that it finished, and its record mustn't go to the server twice.
 * 7.07: with no card every delivered record is marked in flash instead, so one with no mark is queued (the same
 * values twice, at worst, for the last record from before the card failed or from an older version).
 * A record marked sent is never queued: a card put back after an erase without it has old files that say
 * "not finished" (001961, 2026-12-20). */
static void queue_unfinished_slot(int32_t slot_id)
{
    const flash_log_page_t *newest = flash_log_newest_record();
    char line[16];
    if (!newest || newest->slot_id >= slot_id || newest->payload[0] == '\0') {
        return;
    }
    if (!storage_sd_is_ok()) {
        if (flash_log_left_unsent(slot_id) == 0) {
            return;
        }
    } else if (flash_log_slot_marked_sent(newest->slot_id) ||
        !storage_state_load(LAST_SLOT_FILENAME, line, sizeof(line)) || strlen(line) < 10 ||
        newest->slot_id <= (int32_t)atol(line) ||
        !storage_state_load(FLASH_SYNC_FILENAME, line, sizeof(line)) || strlen(line) < 10 ||
        (uint32_t)atol(line) < newest->seq) {
        return;
    }
    if (flash_log_mark_pending(newest->seq)) {
        ui_inc_backlog_count();
        /* The record starts "NN,YYYY-MM-DD,HH:MM": name the slot as people read it */
        const char *r = newest->record;
        bool readable = strlen(r) >= 19 && r[2] == ',' && r[13] == ',';
        snprintf(s_slot_line, sizeof(s_slot_line), "Slot %.10s %.5s was stored but did not finish (power lost?): queued to send",
                 readable ? r + 3 : "?", readable ? r + 14 : "?");
        storage_log_debug("ERROR", s_slot_line);
    }
}

static telemetry_data_t s_gap_record; /* Used by vMain_Task only */

static bool parse_record_total(const char *record, char *ts, size_t ts_size, unsigned long *out_tips);

/* GAP_RULE_BEGIN */
/* A slot nobody measured gets a row only if this unit holds a record from the same rain day, even a
 * 0 mm one, or from the rain day just before it. In the next rain day the total starts again at 0, and
 * with the unit off no tip was counted, so CUM_RF is 0 (*new_day set). A rain day further on, or one
 * with nothing known, stays empty. Returns the row's signal marker, or 0 for no row. */
static int off_slot_marker(const char *known_close, const char *gap_close, const char *current_close,
                           bool *new_day)
{
    *new_day = false;
    if (known_close[0] == '\0') {
        return 0;
    }
    if (strcmp(known_close, gap_close) != 0) {
        /* The rain day after known_close is the one 08:45 on known_close falls in */
        char probe[16];
        char next_close[12] = "";
        snprintf(probe, sizeof(probe), "%.8s084500", known_close);
        if (!intermcu_rain_close_date(probe, next_close, sizeof(next_close)) ||
            strcmp(next_close, gap_close) != 0) {
            return 0;
        }
        *new_day = true;
    }
    return (strcmp(gap_close, current_close) == 0) ? SIGNAL_OFF_FILLED_TODAY : SIGNAL_OFF_FILLED_PAST;
}

/* The battery in a record, its last field, as 13.38. 0 if it isn't in that form. */
static float record_battery(const char *record)
{
    const char *q = strrchr(record, ',');
    if (!q) {
        return 0.0f;
    }
    q++;
    int whole = 0, digits = 0;
    while (*q >= '0' && *q <= '9') {
        whole = whole * 10 + (*q++ - '0');
        digits++;
    }
    int frac = 0, scale = 1;
    if (*q == '.') {
        q++;
        while (*q >= '0' && *q <= '9' && scale < 100) {
            frac = frac * 10 + (*q++ - '0');
            scale *= 10;
        }
    }
    return (digits > 0) ? (float)whole + (float)frac / (float)scale : 0.0f;
}
/* GAP_RULE_END */


static void __attribute__((noinline)) fill_missed_slots(const telemetry_data_t *telem, int32_t slot_id)
{
    int32_t last_done = load_last_slot();
    if (last_done < 0 || slot_id - last_done <= 1) {
        return; /* First run on this card, or nothing missed */
    }
    if (intermcu_get_845_system() < 0) {
        storage_log_debug("ERROR", "Slots missed: this CTRL can't supply samples");
        return;
    }

    int32_t missed = slot_id - last_done - 1;
    if (missed > GAP_MAX_SLOTS) {
        missed = GAP_MAX_SLOTS;
    }
    snprintf(s_slot_line, sizeof(s_slot_line), "%d slot(s) missed since last run, requesting from CTRL", (int)missed);
    storage_log_debug("GAP", s_slot_line);

    const char *p = telem->present_time;
    int base_yr = (p[0]-'0')*1000 + (p[1]-'0')*100 + (p[2]-'0')*10 + (p[3]-'0');
    int base_mo = (p[4]-'0')*10 + (p[5]-'0');
    int base_da = (p[6]-'0')*10 + (p[7]-'0');

    int filled = 0, off_filled = 0, not_held = 0;
    char request[16];
    char payload[512];

    /* What the newest record says about its rain day: CUM_RF carries on from it */
    char known_close[12] = "";
    char current_close[12] = "";
    float known_cum_mm = 0.0f;
    float known_bat = 0.0f;
    const flash_log_page_t *newest = newest_record_for_rain();
    unsigned long known_tips = 0;
    char known_ts[16];
#if (UNIT_CFG == KSNDMC_TWS)
    /* No rain total in a TWS record: only its time, "NN,YYYY-MM-DD,HH:MM,..." */
    if (newest && strlen(newest->record) >= 19 && newest->record[2] == ',' && newest->record[13] == ',') {
        const char *r = newest->record;
        snprintf(known_ts, sizeof(known_ts), "%.4s%.2s%.2s%.2s%.2s00", r + 3, r + 8, r + 11, r + 14, r + 17);
        if (intermcu_rain_close_date(known_ts, known_close, sizeof(known_close))) {
            known_bat = record_battery(r);
        }
    }
    (void)known_tips;
#else
    if (newest && parse_record_total(newest->record, known_ts, sizeof(known_ts), &known_tips) &&
        intermcu_rain_close_date(known_ts, known_close, sizeof(known_close))) {
        known_cum_mm = (float)known_tips * RF_BUCKET_RESOLUTION;
        known_bat = record_battery(newest->record);
    }
#endif
    intermcu_rain_close_date(telem->present_time, current_close, sizeof(current_close));

    for (int32_t k = missed; k >= 1; k--) {
        int32_t id = slot_id - k;
        int yr = base_yr, mo = base_mo, da = base_da;
        step_back_days(&yr, &mo, &da, (int)(slot_id / 96 - id / 96));
        int slot_min = (int)(id % 96) * 15;
        snprintf(request, sizeof(request), "%04d%02d%02d%02d%02d00", yr, mo, da, slot_min / 60, slot_min % 60);

        hal_power_heartbeat();
        intermcu_request_record(request);

        memcpy(&s_gap_record, telem, sizeof(s_gap_record));
        int state = 0;
        for (int waited = 0; waited < GAP_REPLY_WAIT_MS && state == 0; waited += 20) {
            vTaskDelay(20 / portTICK_RATE_MS);
            state = intermcu_poll_record(&s_gap_record);
        }

#if (UNIT_CFG == KSNDMC_TWS)
        if (state == 1) {
            limit_wind_speed(&s_gap_record);
        }
#endif
        if (state == 1) {
#if (UNIT_CFG != KSNDMC_TWS)
            /* 7.02: a measured row keeps the never-dip rule too. A CTRL that lost power (its total
             * restarts at 0) and then ran slots the LPC1768 missed has low totals in those samples:
             * they went out as they were, and the live record then carried on from the low row. */
            keep_cum_from_dipping(&s_gap_record);
#endif
            format_slot_payload(payload, sizeof(payload), &s_gap_record, SIGNAL_GAP_FILLED);
            s_archive_slot_id = id;
            archive_slot(&s_gap_record, SIGNAL_GAP_FILLED, payload);
            slot_result_t result = save_slot_for_retry(&s_gap_record, payload);
            snprintf(s_slot_line, sizeof(s_slot_line), "%.14s,%.14s,%s,GAP_FILLED,0,%d,0,,,%u",
                     telem->present_time, request, (result == SLOT_LOST) ? "LOST" : "BACKLOG",
                     SIGNAL_GAP_FILLED, (unsigned int)ui_get_backlog_count());
            storage_log_debug("SLOT", s_slot_line);
            storage_log_slot(s_slot_line);
            filled++;
            /* Measured: the rows after it carry on from this */
            intermcu_rain_close_date(request, known_close, sizeof(known_close));
            known_cum_mm = s_gap_record.rf_cum_mm;
            known_bat = s_gap_record.bat1_volt;
        } else if (state == -1) {
            /* The LPC845 was off too, so this slot was never measured */
            char gap_close[12] = "";
            intermcu_rain_close_date(request, gap_close, sizeof(gap_close));
            bool new_day = false;
            int marker = off_slot_marker(known_close, gap_close, current_close, &new_day);
#if (UNIT_CFG == KSNDMC_TWS)
            /* Temperature, humidity and wind weren't measured, and aren't estimated: the row stays empty */
            marker = 0;
#endif
            if (marker == 0) {
                not_held++;
                continue;
            }
            strncpy(s_gap_record.slot_time, request, sizeof(s_gap_record.slot_time) - 1);
            s_gap_record.slot_time[sizeof(s_gap_record.slot_time) - 1] = '\0';
            s_gap_record.rf_tips_15m = 0;
            s_gap_record.rf_15m_mm = 0.0f;
            s_gap_record.rf_cum_mm = new_day ? 0.0f : known_cum_mm;
            s_gap_record.bat1_volt = known_bat; /* The signal value is what marks a filled row */
            format_slot_payload(payload, sizeof(payload), &s_gap_record, marker);
            s_archive_slot_id = id;
            archive_slot(&s_gap_record, marker, payload);
            slot_result_t result = save_slot_for_retry(&s_gap_record, payload);
            snprintf(s_slot_line, sizeof(s_slot_line), "%.14s,%.14s,%s,OFF_FILLED,0,%d,0,,,%u",
                     telem->present_time, request, (result == SLOT_LOST) ? "LOST" : "BACKLOG",
                     marker, (unsigned int)ui_get_backlog_count());
            storage_log_debug("SLOT", s_slot_line);
            storage_log_slot(s_slot_line);
            off_filled++;
        } else {
            storage_log_debug("ERROR", "CTRL silent on sample request: gap fill stopped");
            break;
        }
    }

    snprintf(s_slot_line, sizeof(s_slot_line), "Gap fill done: %d measured, %d not measured, %d left empty", filled, off_filled, not_held);
    storage_log_debug("GAP", s_slot_line);
    if (not_held > 0) {
        snprintf(s_slot_line, sizeof(s_slot_line), "%.14s,,EMPTY,NO_DATA_FOR_RAIN_DAY,0,0,0,,,%d", telem->present_time, not_held);
        storage_log_slot(s_slot_line);
    }
}

/* RAIN_PARSE_BEGIN */
/* Tips held in a TRG record ("NN,YYYY-MM-DD,HH:MM,rf15,cum,csq,bat"), with its time as
 * YYYYMMDDHHMM00. False if the record isn't in that form. */
static bool parse_record_total(const char *record, char *ts, size_t ts_size, unsigned long *out_tips)
{
    const char *p = record;
    const char *field[5];
    for (int i = 0; i < 5; i++) {
        field[i] = p;
        p = strchr(p, ',');
        if (!p) {
            return false;
        }
        p++;
    }
    /* field[1] is the date, [2] the time, [4] the total in mm, as 12.50 */
    if (field[2] - field[1] != 11 || field[3] - field[2] != 6) {
        return false;
    }
    snprintf(ts, ts_size, "%.4s%.2s%.2s%.2s%.2s00", field[1], field[1] + 5, field[1] + 8, field[2], field[2] + 3);

    unsigned long whole = 0, hundredths = 0;
    const char *q = field[4];
    while (*q >= '0' && *q <= '9') {
        whole = whole * 10 + (unsigned long)(*q++ - '0');
    }
    if (*q != '.' || q[1] < '0' || q[1] > '9' || q[2] < '0' || q[2] > '9') {
        return false;
    }
    hundredths = whole * 100 + (unsigned long)(q[1] - '0') * 10 + (unsigned long)(q[2] - '0');

    unsigned long bucket = (unsigned long)(RF_BUCKET_RESOLUTION * 100.0f + 0.5f);
    *out_tips = (hundredths + bucket / 2) / bucket;
    return true;
}
/* RAIN_PARSE_END */

#if (UNIT_CFG != KSNDMC_TWS)
/* RAIN_RETURN_BEGIN */
/* 7.06: the total handed back with $T has no check of its own, and a digit changed on the cable would
 * raise CUM_RF until 08:45. What the CTRL then reports (in frames that are checked) must be what it had
 * plus what was returned, plus the rain of a slot closed in between. A higher total is thrown away: $R
 * restarts the CTRL's at 0, and the never-dip rule carries CUM_RF on from this unit's own last record.
 * (A lower one needs nothing: that rule covers it.) */
static bool s_rain_back_check = false;  /* A total was returned and not yet checked */
static long s_rain_back_want;           /* Tips */
static char s_rain_back_slot[16];       /* The CTRL's last slot when it was sent */

static long mm_to_tips(float mm)
{
    return (long)(mm / RF_BUCKET_RESOLUTION + 0.5f);
}

static void rain_return_sent(const telemetry_data_t *before, unsigned long tips)
{
    s_rain_back_want = mm_to_tips(before->rf_cum_mm) + (long)tips;
    strncpy(s_rain_back_slot, before->slot_time, sizeof(s_rain_back_slot) - 1);
    s_rain_back_check = true;
}

/* use: the readings a record is about to be made from, or NULL */
static void __attribute__((noinline)) rain_return_check(telemetry_data_t *use)
{
    static telemetry_data_t now;
    if (!s_rain_back_check || intermcu_845_wants_rain_total()) {
        return;     /* Nothing returned, or the CTRL has not taken it yet */
    }
    if (!intermcu_get_telemetry(&now)) {
        return;     /* Asked for after the test above: never from before the CTRL took it */
    }
    long most = s_rain_back_want;
    if (strncmp(now.slot_time, s_rain_back_slot, 14) != 0) {
        most += (long)now.rf_tips_15m;
    }
    long have = mm_to_tips(now.rf_cum_mm);
    if (have <= most) {
        s_rain_back_check = false;
        return;
    }
    char msg[96];
    snprintf(msg, sizeof(msg), "CTRL took a wrong rain total (%ld tips, not %ld): restarted from the records", have, most);
    storage_log_debug("ERROR", msg);
    hal_power_rain_reset();     /* Checked again: sent once more if the CTRL missed it */
    if (use) {
        use->rf_cum_mm = 0.0f;  /* keep_cum_from_dipping() puts back the record's total and this slot's rain */
    }
}
/* RAIN_RETURN_END */
#endif

/* CUM_RF must never dip. The LPC845 keeps the total in RAM, so after a restart it asks for it back:
 * this returns the total from the newest stored record, if that is from the same rain day. The
 * LPC845 adds it once, on top of any tips since the restart. Only the rain that fell while it had
 * no power is missing. */
static void rain_total_restore_step(const telemetry_data_t *telem)
{
    static portTickType s_next_try = 0;
    portTickType now = xTaskGetTickCount();
    if (!intermcu_845_wants_rain_total()) {
#if (UNIT_CFG != KSNDMC_TWS)
        if ((long)(now - s_next_try) >= 0) {
            s_next_try = now + (3000 / portTICK_RATE_MS);
            rain_return_check(NULL);
        }
#endif
        return;
    }

    if ((long)(now - s_next_try) < 0) {
        return;
    }
    s_next_try = now + (3000 / portTICK_RATE_MS); /* Until a frame says the LPC845 has it */

    unsigned long tips = 0;
#if (UNIT_CFG != KSNDMC_TWS)
    const flash_log_page_t *rec = newest_record_for_rain();
    char ts[16], stored_close[12], current_close[12];
    if (rec && parse_record_total(rec->record, ts, sizeof(ts), &tips) &&
        intermcu_rain_close_date(ts, stored_close, sizeof(stored_close)) &&
        intermcu_rain_close_date(telem->present_time, current_close, sizeof(current_close)) &&
        strcmp(stored_close, current_close) == 0) {
        snprintf(s_slot_line, sizeof(s_slot_line), "CTRL restarted: returning CUM_RF of %lu tips from record %.12s", tips, ts);
    } else {
        tips = 0;
        snprintf(s_slot_line, sizeof(s_slot_line), "CTRL restarted: no stored total for this rain day");
    }
#else
    (void)telem;
    snprintf(s_slot_line, sizeof(s_slot_line), "CTRL restarted: this profile has no rain total");
#endif
    storage_log_debug("RAIN", s_slot_line);
#if (UNIT_CFG != KSNDMC_TWS)
    rain_return_sent(telem, tips);
#endif
    hal_power_rain_restore(tips);
}

/* No clock means no record. A dead RTC with no network would otherwise hold the modem on for the
 * full wait at every slot. */
static bool __attribute__((noinline)) clock_wait_is_over(void)
{
    uint32_t up_sec = xTaskGetTickCount() / configTICK_RATE_HZ;
    if (up_sec > SLOT_CLOCK_WAIT_SEC) {
        return true;
    }
    modem_status_t status;
    sim7600_get_status(&status);
    return up_sec > SLOT_CLOCK_NO_NET_SEC && !status.is_registered;
}

/* No clock and no network to get one from (a CTRL whose RTC failed, after a power cut: CTRL v1.12
 * gives no time then). Before the slot is given up, GPS is asked for the time once a boot: it needs
 * the modem on, not a network. The modem supervisor has normally powered it already. */
static bool __attribute__((noinline)) clock_from_gps(void)
{
    storage_log_debug("ERROR", "No clock and no network: trying GPS for the time");
    if (!sim7600_acquire(30000)) {
        storage_log_debug("GPS", "Modem busy: no GPS time");
        return false;
    }
    sim7600_clear_cancel();
    hal_power_heartbeat();
    if (!sim7600_modem_answered()) {
        sim7600_power_on();     /* Registered or not: GPS needs only a modem that answers */
    }
    bool tried = sim7600_modem_answered();
    if (tried) {
        hal_power_heartbeat();
        sim7600_gps_update("");
    } else {
        storage_log_debug("GPS", "Modem not answering: no GPS time");
    }
    sim7600_release();
    hal_power_heartbeat();
    return tried;
}

/* Is the LPC845 sending good status frames right now? It sends one a second. */
#define LINK_CHECK_SEC 5
static bool lpc845_link_alive(void)
{
    uint32_t bytes, frames, good_before, good_after;
    intermcu_get_link_stats(&bytes, &frames, &good_before, NULL, 0);
    vTaskDelay((LINK_CHECK_SEC * 1000) / portTICK_RATE_MS);
    intermcu_get_link_stats(&bytes, &frames, &good_after, NULL, 0);
    return good_after != good_before;
}

/* The LPC845 names each slot by its own clock. With that clock lost (RTC reset to 2000, or read as
 * zeros) the name is invalid, so the slot gets this clock's name for it (taken when the slot began:
 * the gap fill and hold that follow could run past the next boundary). The rain is still the count
 * the LPC845 closed for the slot. */
static bool __attribute__((noinline)) name_slot_if_845_clock_lost(telemetry_data_t *telem, const char *own_name)
{
    const char *st = telem->slot_time;
    bool valid = strlen(st) >= 12;
    for (int i = 0; valid && i < 12; i++) {
        valid = (st[i] >= '0' && st[i] <= '9');
    }
    if (valid) {
        int yr = (st[0]-'0')*1000 + (st[1]-'0')*100 + (st[2]-'0')*10 + (st[3]-'0');
        int mo = (st[4]-'0')*10 + (st[5]-'0');
        int da = (st[6]-'0')*10 + (st[7]-'0');
        valid = yr >= 2024 && mo >= 1 && mo <= 12 && da >= 1 && da <= 31;
    }
    if (valid && strncmp(st, own_name, 12) == 0) {
        return false;
    }
    char was[16];
    strncpy(was, st, sizeof(was) - 1);
    was[sizeof(was) - 1] = '\0';
    snprintf(telem->slot_time, sizeof(telem->slot_time), "%.14s", own_name);
    if (valid) {
        /* A good name, but another slot's (review, v6.9.51; 001903 13 Nov: 15:30 stored as a second
         * 15:15). CTRL closes a slot only when it sees the boundary minute.
         * - CTRL's record is for a LATER slot (a gap fill and hold ran past the next boundary): CTRL
         *   has this slot's own sample stored, so it is asked for it ($G), as a gap fill does, and the
         *   slot gets its own rain and CUM_RF (review, v6.9.52).
         * - Otherwise (an EARLIER slot: a clock set forward over the boundary minute skipped the close,
         *   or CTRL has no sample): the slot keeps this clock's name and no 15-min rain of its own.
         *   Tips CTRL hasn't closed come in a later slot and CUM_RF stays CTRL's total, so the day's
         *   rain is not lost or counted twice. TWS uses the live readings (the caller). */
        if (strncmp(was, own_name, 12) > 0) {
            intermcu_request_record(own_name);
            memcpy(&s_gap_record, telem, sizeof(s_gap_record));
            int state = 0;
            for (int waited = 0; waited < GAP_REPLY_WAIT_MS && state == 0; waited += 20) {
                vTaskDelay(20 / portTICK_RATE_MS);
                state = intermcu_poll_record(&s_gap_record);
            }
            if (state == 1) {
                memcpy(telem, &s_gap_record, sizeof(*telem));
                snprintf(telem->slot_time, sizeof(telem->slot_time), "%.14s", own_name);
                snprintf(s_slot_line, sizeof(s_slot_line), "CTRL record later (%.12s): own sample used for %.12s",
                         was, telem->slot_time);
                storage_log_debug("ERROR", s_slot_line);
                return false;
            }
        }
        telem->rf_15m_mm = 0.0f;
        telem->rf_tips_15m = 0;
        snprintf(s_slot_line, sizeof(s_slot_line), "CTRL record %.12s, not %.12s: named by own clock, no 15-min rain",
                 was, telem->slot_time);
        storage_log_debug("ERROR", s_slot_line);
        return true;
    }
    snprintf(s_slot_line, sizeof(s_slot_line), "CTRL clock lost (slot %.14s): named %.14s by own clock",
             was[0] ? was : "none", telem->slot_time);
    storage_log_debug("ERROR", s_slot_line);
    return true;
}

/* A value no gauge or battery can give points at a fault (a damaged frame that passed its check, a
 * broken divider). It is logged so it shows in ERRORS.TXT, and sent as read: nothing is invented. */
#define SANE_RAIN_15M_MAX_MM  100.0f  /* 200 tips in 15 minutes */
/* No battery range check yet: the battery (12 V now, possibly 3.3-3.7 V) waits for the new power
 * design, and its limits will come with the low-voltage cut-off as a per-unit setting. */
static void __attribute__((noinline)) note_values_out_of_range(const telemetry_data_t *telem)
{
    char v[8];
    /* Not a battery limit: no unit runs on this, so the sense line is broken or unplugged (1922,
     * new TWS cable, 0.23 V, 2026-11-09). Sent as read. */
    if (telem->bat1_volt < BATTERY_SENSE_FAULT_V) {
        fmt_fixed(v, sizeof(v), telem->bat1_volt, 4, 2);
        snprintf(s_slot_line, sizeof(s_slot_line), "Battery %s V: sense line broken?", v);
        storage_log_debug("ERROR", s_slot_line);
    }
#if (UNIT_CFG != KSNDMC_TWS)
    if (telem->rf_15m_mm > SANE_RAIN_15M_MAX_MM) {
        fmt_fixed(v, sizeof(v), telem->rf_15m_mm, 5, 2);
        snprintf(s_slot_line, sizeof(s_slot_line), "15-min rain %s mm impossible: check gauge", v);
        storage_log_debug("ERROR", s_slot_line);
    }
#else
    if (tws_th_missing(telem)) {
        storage_log_debug("ERROR", "No temp/humidity: sent as 0, check sensor");
    }
#endif
}

#if (UNIT_CFG == KSNDMC_TWS)
/* A 15-min average above WS_AVG_MAX_MPS is pulse noise (a mains supply on 001903, 2026-11-13), not
 * wind: the record says 0.0 and ERRORS.TXT keeps what was read. */
static void __attribute__((noinline)) limit_wind_speed(telemetry_data_t *telem)
{
    if (telem->wind_speed_avg > WS_AVG_MAX_MPS) {
        char v[10];
        fmt_fixed(v, sizeof(v), telem->wind_speed_avg, 5, 1);
        snprintf(s_slot_line, sizeof(s_slot_line), "Wind %s m/s for %.12s impossible: sent 0.0, check supply/cable",
                 v, telem->slot_time);
        storage_log_debug("ERROR", s_slot_line);
        telem->wind_speed_avg = 0.0f;
    }
}
#endif

#if (UNIT_CFG != KSNDMC_TWS)
/* CUM_RF never drops within a rain day, whatever went wrong elsewhere. Normally the LPC845's total
 * is the last record's plus this slot's rain, so this does nothing. */
static void __attribute__((noinline)) keep_cum_from_dipping(telemetry_data_t *telem)
{
    unsigned long tips = 0;
    char ts[16], stored_close[12], current_close[12];
    const flash_log_page_t *rec = newest_record_for_rain();
    if (!rec || !parse_record_total(rec->record, ts, sizeof(ts), &tips) ||
        !intermcu_rain_close_date(ts, stored_close, sizeof(stored_close)) ||
        !intermcu_rain_close_date(slot_timestamp(telem), current_close, sizeof(current_close)) ||
        strcmp(stored_close, current_close) != 0) {
        return; /* Nothing yet this rain day: a new day starts from zero (7.02: the record's own slot) */
    }
    float floor_mm = (float)tips * RF_BUCKET_RESOLUTION;
    /* This slot's rain counts on top, unless the newest record already is this slot */
    if (strncmp(ts, telem->slot_time, 12) != 0) {
        floor_mm += telem->rf_15m_mm;
    }
    if (telem->rf_cum_mm < floor_mm - 0.01f) {
        char have[8], keep[8];
        fmt_fixed(have, sizeof(have), telem->rf_cum_mm, 5, 2);
        fmt_fixed(keep, sizeof(keep), floor_mm, 5, 2);
        snprintf(s_slot_line, sizeof(s_slot_line), "CUM_RF would have dropped to %s mm, keeping %s mm", have, keep);
        storage_log_debug("ERROR", s_slot_line);
        telem->rf_cum_mm = floor_mm;
    }
}
#endif

/* Runs one slot from start to finish. The UI cannot power down while this is running. */
/* Once a boot, in a slot: the CTRL's clock chip has failed and the CTRL keeps the time itself
 * (CTRL v1.11). Same text each time, so the error log counts repeats instead of filling up. */
static void note_ctrl_clock(void)
{
    static bool s_noted = false;
    int st = intermcu_845_rtc_state();
    if (s_noted || st <= 0) {
        return;
    }
    s_noted = true;
    storage_log_debug("ERROR", st == 1 ? "CTRL RTC not answering: soft clock (~1%), repair RTC"
                                       : "CTRL RTC stopped: soft clock (~1%), repair RTC");
}

/* A slot that sends nothing (CTRL silent, or sending stopped) still listens for SMS on listening
 * slots: a unit with a fault is just the one the office must reach.
 * The modem is switched off with everything else when the slot ends. */
static void __attribute__((noinline)) sms_only_session(const telemetry_data_t *telem, int32_t slot_id)
{
    const int slot = slot_of_day(slot_id);
    /* 7.07: and once an hour it asks the office: a unit stopped from there is started again from there */
#if ENABLE_OTA
    const bool office = ota_hourly_due(slot);
#else
    const bool office = false;
#endif
    if ((!office && !is_listening_slot(slot)) || (s_power_lost_now && power_saving_now())) {
        return;
    }
    bool acquired = false;
    for (int waited = 0; waited < 60 && !acquired; waited += 5) {
        acquired = sim7600_acquire(5000);
    }
    if (!acquired) {
        storage_log_debug("SMS", "Modem busy: no SMS or office this slot");
        return;
    }
    sim7600_clear_cancel();
    const portTickType budget_end = xTaskGetTickCount() + (SLOT_SEND_BUDGET_SEC * 1000 / portTICK_RATE_MS);
    storage_log_debug("SMS", "No record to send this slot: modem on for SMS or office");
    hal_power_heartbeat();
    if (sim7600_power_on()) {
#if ENABLE_OTA
        if (office) {
            ota_hourly_step(slot, false);
        }
#endif
        sms_listen(telem, xTaskGetTickCount(), budget_end, slot);
        /* No server answer corrects the clock in a session that sends nothing (VARSHA STOP, CTRL
         * silent): the network's time does. After the window, so the modem has had it by then. */
        sim7600_correct_clock_from_network();
    }
    power_held();
    sim7600_release();
}

/* A slot that makes no record: SMS on a listening slot, then off */
static void slot_without_record(const telemetry_data_t *telem, int32_t slot_id)
{
    sms_only_session(telem, slot_id);
    do_requested_erase();   /* An ERASE_DATA heard just now, before the power-off */
    ui_set_slot_busy(false);
    if (!ui_is_display_active() && !ui_is_operator_touched()) {
        ui_enter_sleep();
    }
}

static void run_slot(telemetry_data_t *telem, int min, int sec, int32_t slot_id)
{
    ui_set_slot_busy(true);
    note_ctrl_clock();

    s_last_slot_id = slot_id;
    const portTickType slot_begin = xTaskGetTickCount();

    /* This clock's name for the slot, from the time the scheduler just checked */
    char own_name[16];
    snprintf(own_name, sizeof(own_name), "%.10s%02d00", telem->present_time, ((min % 60) / 15) * 15);

    /* v6.9.59: restarted inside a slot that had already finished (an OTA install restarts the unit at
     * the slot's end, and the scheduler then found the slot due again): its record is not sent twice
     * (1922, 17 Nov: 13:30 and 15:15 records each sent twice) */
    if (slot_finished(slot_id)) {
        snprintf(s_slot_line, sizeof(s_slot_line), "Slot %ld finished before restart: not resent", (long)slot_id);
        storage_log_debug("SLOT", s_slot_line);
        ui_set_slot_busy(false);
        if (!ui_is_display_active() && !ui_is_operator_touched()) {
            if (fw_app_trial_unconfirmed()) {
                ui_sleep_when_confirmed();
            }
            ui_enter_sleep();
        }
        return;
    }
    /* 7.07: the clock was put back over slots already recorded: no second record of a slot with other
     * values (its rain is in the day total of the next new slot). The newest one is this slot run again
     * after a restart: archive_slot resends it as stored. */
    if (flash_log_newest_slot() != slot_id && flash_log_has_slot(slot_id)) {
        snprintf(s_slot_line, sizeof(s_slot_line), "Slot %ld already recorded (clock put back): not made again", (long)slot_id);
        storage_log_debug("SLOT", s_slot_line);
        slot_without_record(telem, slot_id);
        return;
    }
#if ENABLE_OTA
    if (!sending_stopped()) {   /* 7.07: a stopped unit sends nothing: that says nothing about new firmware */
        ota_slot_begin();
    }   /* v6.9.64: new firmware that delivers nothing for 2 h goes back */
#endif

    /* With the LPC845 silent (hung, or on a failed firmware trial) there's no rain, battery or
     * total to report, and a record of zeros would pull CUM_RF down. So nothing is sent or stored.
     * This slot stays unmarked, so the first good slot afterwards fills it in the usual way. */
    if (!lpc845_link_alive()) {
        snprintf(s_slot_line, sizeof(s_slot_line), "No status frames from CTRL: no record for slot %ld", (long)slot_id);
        storage_log_debug("ERROR", s_slot_line);
        slot_without_record(telem, slot_id);
        return;
    }

    /* Queue an unfinished slot and anything missed in the wait below, so they can't delay this slot's
     * record. Not while sending is stopped: those would go out after VARSHA RESUME. */
    if (!sending_stopped()) {
        queue_unfinished_slot(slot_id);
        fill_missed_slots(telem, slot_id);
    }
    s_archive_slot_id = slot_id;

    /* Slot boundary guard: servers reject a record sent under 62s after its slot boundary.
     * min and sec were read before the link check and gap fill, so that time counts too. */
    int elapsed_sec = (min % 15) * 60 + sec + (int)((xTaskGetTickCount() - slot_begin) / configTICK_RATE_HZ);
    if (elapsed_sec < SLOT_HOLD_GUARD_SEC) {
        int wait_sec = SLOT_HOLD_GUARD_SEC - elapsed_sec;
        /* Build 12: was "for sensors"; the record was closed at the boundary, the wait is the server's */
        snprintf(s_slot_line, sizeof(s_slot_line), "Holding %ds (server takes from +%ds)", wait_sec, SLOT_HOLD_GUARD_SEC);
        storage_log_debug("SLOT", s_slot_line);
        for (int w = 0; w < wait_sec; w++) {
            wd_checkin();
            fw_app_ctrl_poll();     /* v6.9.62: so a timed slot knows the CTRL version (health report) */
            vTaskDelay(1000 / portTICK_RATE_MS);
        }
    }
    /* Re-read fresh telemetry */
    intermcu_get_telemetry(telem);
    bool ctrl_had_no_record = name_slot_if_845_clock_lost(telem, own_name);
#if (UNIT_CFG == KSNDMC_TWS)
    /* The CTRL keeps its slot readings in RAM only: one that has just restarted has no record for
     * this slot and gives zeros (001903, 2026-11-12 16:34). Its live readings are at most 10 s old
     * (CTRL v1.13 also reads the sensor at start-up): temperature, humidity and wind direction are
     * spot values anyway; wind speed is the average since the restart. */
    if (ctrl_had_no_record) {
        telem->temp_c = telem->live_temp_c;
        telem->humidity_pct = telem->live_humidity_pct;
        telem->wind_speed_avg = telem->live_wind_speed;
        telem->wind_dir_deg = telem->live_wind_dir_deg;
        storage_log_debug("SLOT", "No CTRL record: live readings used");
    } else if (tws_th_missing(telem) && telem->live_temp_c != 0.0f && telem->live_humidity_pct != 0.0f) {
        /* 7.06: one failed read at the slot, the sensor answers now: a real reading instead of 0 */
        telem->temp_c = telem->live_temp_c;
        telem->humidity_pct = telem->live_humidity_pct;
        storage_log_debug("SLOT", "Temp/hum 0 at the slot: live readings used");
    }
    limit_wind_speed(telem);
#else
    (void)ctrl_had_no_record;
#endif
#if (UNIT_CFG != KSNDMC_TWS)
    rain_return_check(telem);
    keep_cum_from_dipping(telem);
#endif
    note_values_out_of_range(telem);

    const char *boot_mode = ui_was_scheduled_boot() ? "SCHEDULED" : "OPERATOR";
    char s_bat[8], s_rf15[8], s_rfday[8];
    fmt_fixed(s_rf15, sizeof(s_rf15), telem->rf_15m_mm, 5, 2);
    fmt_fixed(s_rfday, sizeof(s_rfday), telem->rf_cum_mm, 5, 2);
    fmt_fixed(s_bat, sizeof(s_bat), telem->bat1_volt, 4, 2);
    snprintf(s_slot_line, sizeof(s_slot_line), "time=%.14s slot=%.14s boot=%s bat=%sV rain15=%s rainday=%s",
             telem->present_time, telem->slot_time, boot_mode, s_bat, s_rf15, s_rfday);
    storage_log_debug("SLOT_START", s_slot_line);

    portTickType start_tick = xTaskGetTickCount();
    int attempts = 0;
    int csq = -113;
    const char *reason = "UNKNOWN";
    slot_result_t result = execute_slot_transmission(telem, &attempts, &csq, &reason);
#if ENABLE_OTA
    if (result == SLOT_BACKLOG || result == SLOT_LOST) {
        ota_slot_not_sent(slot_of_day(s_archive_slot_id), telem->present_time);
    }
#endif
    unsigned int duration_sec = (unsigned int)((xTaskGetTickCount() - start_tick) / configTICK_RATE_HZ);

    static const char *const result_names[] = {"SENT", "BACKLOG", "LOST", "STOPPED"};
    snprintf(s_slot_line, sizeof(s_slot_line), "%.14s,%.14s,%s,%s,%d,%d,%u,%s,%s,%u",
             telem->present_time, telem->slot_time, result_names[result], reason, attempts, csq,
             duration_sec, s_bat, boot_mode, (unsigned int)ui_get_backlog_count());
    storage_log_debug("SLOT_END", s_slot_line);
    storage_log_slot(s_slot_line);
    if (ui_was_scheduled_boot()) {
        health_note_slot(duration_sec);     /* 7.03: time on per slot, in flash too (health.c) */
    }
    {
        uint32_t link_bytes, link_frames, link_good;
        intermcu_get_link_stats(&link_bytes, &link_frames, &link_good, NULL, 0);
        snprintf(s_slot_line, sizeof(s_slot_line), "Status frames this boot: %lu good, %lu damaged",
                 (unsigned long)link_good, (unsigned long)intermcu_get_bad_frames());
        storage_log_debug("LINK", s_slot_line);

        /* Lowest free stack each task has reached since boot, in 4-byte words */
        snprintf(s_slot_line, sizeof(s_slot_line), "Stack free: Ui %u Modem %u Main %u Disk %u, heap free %u",
                 (unsigned int)uxTaskGetStackHighWaterMark(s_ui_task),
                 (unsigned int)uxTaskGetStackHighWaterMark(s_modem_task),
                 (unsigned int)uxTaskGetStackHighWaterMark(s_main_task),
                 (unsigned int)uxTaskGetStackHighWaterMark(s_disk_task),
                 (unsigned int)xPortGetFreeHeapSize());
        storage_log_debug("STACK", s_slot_line);
    }

    /* Only now: a restart mid-slot refills this one rather than losing it */
    save_last_slot(slot_id);
    LPC_RTC->GPREG4 = 0;    /* A slot finished: any run of fault restarts is over */
    const bool erased = do_requested_erase();   /* Before the power-off below */
    (void)erased;
#if ENABLE_OTA
    /* Not in a slot that ended with an erase: nothing would say after the restart that it is done, and it would be
     * recorded again with the day total at 0. The file waits for the next slot. */
    if (!erased) {
        ota_install_step(result == SLOT_SENT ? s_last_record_seq : 0);     /* Restarts the unit if a downloaded firmware file is ready */
    }
#endif

    ui_set_slot_busy(false);

    /* If station was woken in unattended sentry mode AND display is not active:
     * enter sleep. If operator is browsing or display is active, stay awake! */
    if (!ui_is_display_active() && !ui_is_operator_touched()) {
        storage_log_debug("PWR", "Slot done -> sleep");
        if (fw_app_trial_unconfirmed()) {
            ui_sleep_when_confirmed();  /* Refused below: retried once the firmware is confirmed (v6.9.59) */
        }
        ui_enter_sleep();
    } else {
        storage_log_debug("PWR", "Operator active on keypad/LCD, remaining awake");
    }
}

static void __attribute__((noinline)) log_boot_header(void)
{
    storage_log_mount();

    flash_log_init();
    uint32_t flash_pending = flash_log_pending_count();
    ui_set_backlog_count(ui_get_backlog_count() + flash_pending);

    char boot_info[140];
    snprintf(boot_info, sizeof(boot_info), "=== BOOT %s Station=%s Profile=%s ResetReason=0x%02X%s%s%s%s%s ===",
             UNIT_NAME, flash_nvram_get_station_id(),
             (UNIT_CFG == KSNDMC_TRG) ? "KSNDMC_TRG" :
             (UNIT_CFG == BIHAR_TRG) ? "BIHAR_TRG" : "KSNDMC_TWS",
             (unsigned int)s_reset_reason,
             (s_reset_reason & 0x01) ? " POWER-ON" : "",
             (s_reset_reason & 0x02) ? " EXTERNAL" : "",
             (s_reset_reason & 0x04) ? " WATCHDOG" : "",
             (s_reset_reason & 0x08) ? " BROWNOUT" : "",
             (s_reset_reason == 0) ? " SOFTWARE" : "");
    storage_log_debug("BOOT", boot_info);
    if (flash_nvram_init_state() == NVRAM_ID_RECOVERED) {
        snprintf(boot_info, sizeof(boot_info), "Settings blank: station ID %s from newest record",
                 flash_nvram_get_station_id());
        storage_log_debug("ERROR", boot_info);
    } else if (flash_nvram_init_state() == NVRAM_ID_LOST) {
        snprintf(boot_info, sizeof(boot_info), "Settings blank, no ID in records: running as %s, set ID",
                 flash_nvram_get_station_id());
        storage_log_debug("ERROR", boot_info);
    }
    log_previous_crash();

    uint32_t bk_count = storage_backlog_get_pending_count();
    char bk_info[64];
    snprintf(bk_info, sizeof(bk_info), "Pending Backlogs: %u on SD, %u in flash", (unsigned int)bk_count, (unsigned int)flash_pending);
    storage_log_debug("BOOT", bk_info);
    storage_log_power_off_mark();

    snprintf(bk_info, sizeof(bk_info), "Flash log holds %u records", (unsigned int)flash_log_record_count());
    storage_log_debug("BOOT", bk_info);

    snprintf(bk_info, sizeof(bk_info), "Free heap after task creation: %u bytes", (unsigned int)xPortGetFreeHeapSize());
    storage_log_debug("BOOT", bk_info);

    /* Last Logged: the newest record the server got. The flash log needs no card; the SD copy is
     * only for a unit whose flash log has no such record. */
    const flash_log_page_t *delivered = flash_log_last_delivered();
    const char *r = delivered ? delivered->record : "";
    if (strlen(r) >= 19 && r[2] == ',' && r[13] == ',') {
        /* "NN,YYYY-MM-DD,HH:MM,..." to "DD-MM-YYYY HH:MM" */
        char last_logged[20];
        snprintf(last_logged, sizeof(last_logged), "%.2s-%.2s-%.4s %.5s", r + 11, r + 8, r + 3, r + 14);
        flash_nvram_note_last_logged(last_logged);
    } else {
        char last_logged[24];
        if (storage_state_load(LAST_LOGGED_FILENAME, last_logged, sizeof(last_logged))) {
            for (int i = (int)strlen(last_logged) - 1; i >= 0 && (last_logged[i] == ' ' || last_logged[i] == '\r' || last_logged[i] == '\n'); i--) {
                last_logged[i] = '\0';
            }
            flash_nvram_note_last_logged(last_logged);
        }
    }
}

static void vMain_Task(void *pvParameters)
{
    (void)pvParameters;

    log_boot_header();
    fw_app_init();

    if (s_restart_loop) {
        /* Each in flash before the next, as only one waits at a time: the boot's own restart note first */
        for (int w = 0; w < 50 && !errlog_idle(); w++) {
            vTaskDelay(100 / portTICK_RATE_MS);
        }
        storage_log_debug("ERROR", "Restarted by a fault 3 times running: powering off until the next slot");
        for (int w = 0; w < 50 && !errlog_idle(); w++) {
            vTaskDelay(100 / portTICK_RATE_MS);
        }
        vTaskDelay(1000 / portTICK_RATE_MS);    /* And the SD log a moment to write */
        sim7600_power_off();
        hal_power_sleep_system();
        for (;;) {
            wd_checkin();   /* Until the LPC845 cuts the power */
            vTaskDelay(1000 / portTICK_RATE_MS);
        }
    }

    uint32_t heartbeat_sec = 0;
    uint32_t link_log_sec = 0;
    bool s_gps_time_tried = false;  /* Once a boot: see clock_from_gps */
    bool power_checked = false;

    for (;;) {
        /* LPC845 link health: soon after boot, then every 5 minutes */
        if (link_log_sec == 8 || (link_log_sec % 300) == 299) {
            uint32_t bytes, frames, good;
            char last[72];
            intermcu_get_link_stats(&bytes, &frames, &good, last, sizeof(last));
            char wake = '?';
            int reset_status = -1;
            intermcu_get_845_wake(&wake, &reset_status);
            snprintf(s_slot_line, sizeof(s_slot_line), "CTRL link: %lu bytes, %lu frames, %lu good, %lu damaged, woke=%c reset=%d. Last: %s",
                     (unsigned long)bytes, (unsigned long)frames, (unsigned long)good, (unsigned long)intermcu_get_bad_frames(), wake, reset_status, last);
            storage_log_debug(good ? "LINK" : "ERROR", s_slot_line);
            /* CTRL v1.15+ slot wake delay: set at power-off if it differs (hal_power_sleep_system) */
            const int slot_wake = intermcu_get_845_slot_wake();
            if (slot_wake > 0 && slot_wake != SLOT_WAKE_DELAY_SEC) {
                snprintf(s_slot_line, sizeof(s_slot_line), "CTRL slot wake is %ds: set to %ds at power-off", slot_wake, SLOT_WAKE_DELAY_SEC);
                storage_log_debug("LINK", s_slot_line);
            }
        }
        link_log_sec++;

        {
            uint32_t bytes, frames, good;
            intermcu_get_link_stats(&bytes, &frames, &good, NULL, 0);
            fw_app_step(xTaskGetTickCount() / configTICK_RATE_HZ, good);
        }

        /* Sent from this loop so it proves slot scheduling is alive, not just the UI */
        if (++heartbeat_sec >= 60) {
            heartbeat_sec = 0;
            hal_power_heartbeat();
        }

        telemetry_data_t telem;
        memset(&telem, 0, sizeof(telem));
        bool run_now = false, sleep_now = false, gps_now = false;
        xSemaphoreTake(s_sched_lock, portMAX_DELAY);    /* Released before a slot runs */
        intermcu_get_telemetry(&telem);

        int min = 0, sec = 0;
        int32_t slot_id = 0;
        bool clock_ok = parse_slot_clock(&telem, &min, &sec, &slot_id);

        if (ui_is_boot_mode_known()) {
            if (clock_ok) {
                s_waiting_for_clock = false;

                rain_total_restore_step(&telem);

                if (!s_slot_armed) {
                    /* Due now if we booted inside a slot minute, or on a scheduled wake that
                     * came up late. The minute before a boundary just waits for the boundary. */
                    bool due_now = (min % 15) == 0 || (ui_was_scheduled_boot() && (min % 15) != 14);
                    s_last_slot_id = due_now ? (slot_id - 1) : slot_id;
                    s_slot_armed = true;
                    snprintf(s_slot_line, sizeof(s_slot_line), "Scheduler armed at %.14s: %s",
                             telem.present_time, due_now ? "slot due now" : "waiting for next slot");
                    storage_log_debug("SLOT", s_slot_line);
                }

                if (slot_id < s_last_slot_id) {
                    /* Clock was set backwards: don't treat the earlier time as a new slot */
                    storage_log_debug("SLOT", "Clock moved backwards, scheduler re-aligned");
                    s_last_slot_id = slot_id;
                } else if (slot_id > s_last_slot_id) {
                    run_now = true;
                }
            } else if (ui_was_scheduled_boot() && !ui_is_display_active()) {
                /* No valid clock: let the modem supervisor try to get network time */
                if (!s_waiting_for_clock) {
                    s_waiting_for_clock = true;
                    storage_log_debug("ERROR", "Scheduled wake, clock invalid: slot waits");
                }
                if (clock_wait_is_over()) {
                    if (!s_gps_time_tried) {
                        s_gps_time_tried = true;
                        gps_now = true;     /* Outside the lock, then the scheduler looks again */
                    } else {
                        storage_log_debug("ERROR", "Clock still invalid: SLOT LOST, entering sleep");
                        storage_log_slot("NO_CLOCK,NO_CLOCK,LOST,INVALID_CLOCK,0,-113,0,0.00,SCHEDULED,0");
                        sleep_now = true;
                    }
                }
            }
        }
        xSemaphoreGive(s_sched_lock);
        if (!power_checked && ui_is_boot_mode_known()) {
            power_checked = true;
            power_check(clock_ok ? slot_of_day(slot_id) : 1);
        }
        if (run_now) {
            run_slot(&telem, min, sec, slot_id);
        } else if (s_erase_requested) {
            do_requested_erase();   /* Asked by SMS with the LCD on: slots run only here, so none is running */
        } else if (gps_now) {
            clock_from_gps();
        } else if (sleep_now) {
            ui_enter_sleep();
        }

        vTaskDelay(1000 / portTICK_RATE_MS);
    }
}

/* SIM7600 Modem Supervisor Task (Boots modem, monitors registration, polls CSQ/carrier/time) */
static void vModem_Task(void *pvParameters)
{
    (void)pvParameters;

    storage_log_debug("MODEM", "Modem Supervisor Task Started");

    for (;;) {
        wd_checkin();
        if (ui_is_boot_mode_known() && ((ui_is_display_active() && !power_saving_now()) || s_waiting_for_clock)) {
            sim7600_worker_step();
        }
        vTaskDelay(2000 / portTICK_RATE_MS);
    }
}

int main(void)
{
    /* Why did we reset? Logged at boot, then cleared so the next reset reads clean */
    s_reset_reason = LPC_SC->RSID;
    LPC_SC->RSID = 0x0F;

    /* Faults restarting it again and again would hold the unit on and drain the battery. GPREG4
     * counts them; a finished slot or a power-on clears it. */
    uint32_t g0 = LPC_RTC->GPREG0;
    bool by_fault = (s_reset_reason & 0x04) || g0 == CRASH_MAGIC || g0 == STACK_CRASH_MAGIC || g0 == STUCK_MAGIC;
    LPC_RTC->GPREG4 = (by_fault && !(s_reset_reason & 0x01)) ? LPC_RTC->GPREG4 + 1 : 0;
    s_restart_loop = LPC_RTC->GPREG4 >= 3;

    /* Fast settling delay */
    for (volatile int d = 0; d < 50000; d++);

    hal_power_init();
    flash_nvram_init();
    errlog_init();
    ui_display_init();
    intermcu_protocol_init();
    storage_log_init();
    s_sched_lock = xSemaphoreCreateMutex();
    /* CTRL F/W asked for the CTRL bootloader through the ROM loader: does it, then restarts */
    ctrl_isp_boot_check();
    sim7600_init();

    /* Create FreeRTOS Tasks */
    /* UiTask at Priority 3 guarantees instant keypad scan and screen responsiveness */
    xTaskCreate(vUi_Task,     (const signed char *)"UiTask",     512, NULL, 3, &s_ui_task);
    /* 832 words: an SMS command reply that fails, restarts a silent modem and syncs the clock needs
     * about 2.9 KB here (static analysis), more than the 512 words it had from v6.9.10 */
    xTaskCreate(vModem_Task,  (const signed char *)"ModemTask",  832, NULL, 2, &s_modem_task);
    xTaskCreate(vMain_Task,   (const signed char *)"MainTask",   1088, NULL, 1, &s_main_task);
    xTaskCreate(vDisk_Task,   (const signed char *)"DiskTask",   512, NULL, 1, &s_disk_task);
    wd_register(WD_UI, s_ui_task);
    wd_register(WD_MODEM, s_modem_task);
    wd_register(WD_MAIN, s_main_task);

    /* Start the scheduler */
    vTaskStartScheduler();

    for (;;);
    return 0;
}

