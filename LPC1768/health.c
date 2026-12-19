/* Health report (v6.9.60; v6.9.62 once a day). The day check (13:00 + offset) carries a summary of the
 * last whole MET day (08:45 the day before to 08:30 today), so the office sees a station's data delivery,
 * battery and faults without a visit (user, 18 Nov):
 *   sent/bk   records of that day delivered, and how many of them by backlog (later than their slot)
 *   bd/bn     average battery 10:00-15:45 (day) and 22:00-03:45 (night); bmin the lowest that day
 *   ne/err    errors logged that day, and the newest one's text
 * These come from the unit's flash record and error logs, not the card: on 1922 (17 Nov 21:00) the card
 * lost every write of one slot, which counted from SLOTS.CSV would have looked like a missed slot.
 * Only the time on per slot still comes from SLOTS.CSV. The restart counts are kept in HEALTH.DAT,
 * written at a boot after a fault and after each report the server took.
 * LPC 7.03: the restart counts and the time on per (scheduled) slot are also kept in flash (sectors 4-7, a
 * ring of 64 records), since the last report taken. The restart counts are read from there whenever it is
 * usable (a card that died after a restart cannot lose one); the time on per slot from SLOTS.CSV while the
 * card works (as before: the last 24 h), else from flash. So a unit with no card reports all three. */
#include "health.h"
#include "user_config.h"
#include "storage_log.h"
#include "sim7600_driver.h"
#include "flash_nvram.h"
#include "fw_app.h"
#include "fw_update.h"
#include "flash_log.h"
#include "errlog.h"
#include "intermcu_protocol.h"
#include "boot/fw_layout.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "text_scan.h"

#define HEALTH_TAIL_BYTES   9000    /* 96 rows of about 70 bytes, with room */
#define DAY_SEC             86400L

static char s_query[340];
static char s_chunk[257];
static char s_line[128];

/* "12.30" as hundredths of a volt (1230). No atof or %f: they pull in the C library's strtod and double
 * arithmetic, 10 KB and 2.5 KB, more than there is room for. */
static int centivolts(const char *p)
{
    int v = 0, digits = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p++ - '0');
    }
    v *= 100;
    if (*p == '.') {
        for (p++; *p >= '0' && *p <= '9' && digits < 2; p++, digits++) {
            v += (*p - '0') * (digits ? 1 : 10);
        }
    }
    return v;
}

void health_scan_start(health_scan_t *s)
{
    memset(s, 0, sizeof(*s));
}

/* One SLOTS.CSV row. Counts each slot once (a slot can have two rows), only the last 24 hours. */
void health_scan_row(health_scan_t *s, const char *row, const char *now14)
{
    const char *col[10];
    int n = 0;
    col[n++] = row;
    for (const char *p = row; *p && n < 10; p++) {
        if (*p == ',') {
            col[n++] = p + 1;
        }
    }
    if (n < 9 || strncmp(col[1], "20", 2) != 0 || col[2] - col[1] != 15) {
        return;     /* The header, a NO_CLOCK row, or a damaged line */
    }
    char slot[16];
    memcpy(slot, col[1], 14);
    slot[14] = '\0';
    const long age = intermcu_clock_drift_sec(slot, now14);
    if (age < 0 || age >= DAY_SEC - 450 || strcmp(slot, s->last_slot) == 0) {
        return;     /* Older than the 95 slots before this one, or the same slot again */
    }
    strcpy(s->last_slot, slot);
    s->rows++;
    const long dur = atol(col[6]);
    if (strncmp(col[8], "SCHEDULED", 9) == 0 && dur > 0) {
        s->dur_sum += dur;
        s->dur_n++;
    }
}

/* Only what the office page accepts: 0-9 A-Z a-z . , : - (others become '-'); a space as '+', which
 * the query reads as a space (v6.9.62), so a '+' of its own becomes '-' */
static void clean_copy(char *out, size_t size, const char *in)
{
    size_t n = 0;
    for (; in && *in && n < size - 1; in++) {
        const char c = *in;
        const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        c == '.' || c == ',' || c == ':' || c == '-';
        out[n++] = (c == ' ') ? '+' : ok ? c : '-';
    }
    out[n] = '\0';
}

/* ---- the last whole MET day, from the flash logs ---- */

static int two(const char *p)
{
    return (p[0] - '0') * 10 + (p[1] - '0');
}

void health_day_start(health_day_t *d, const char *now14)
{
    memset(d, 0, sizeof(*d));
    d->bmin = 9999;
    d->since = -1;
    if (strlen(now14) < 14) {
        return;
    }
    snprintf(d->now, sizeof(d->now), "%.14s", now14);
    const int hm = two(now14 + 8) * 60 + two(now14 + 10);
    /* Slots since 08:45 (sample number, as in the SD record), then the time into this slot */
    d->since = (long)(((hm / 15) + 61) % 96) * 900L + (long)(hm % 15) * 60L + two(now14 + 12);
    if (hm >= 8 * 60 + 45) {
        memcpy(d->day, now14, 8);       /* The day reported closed at 08:30 today */
    }
}

/* Which day a time is in: 1 the day reported, 0 the day running now, -1 neither or not known */
static int day_of(const health_day_t *d, const char *ts14)
{
    if (d->since < 0 || strncmp(ts14, d->now, 14) > 0) {
        return -1;      /* No clock, or a time after now */
    }
    const long age = intermcu_clock_drift_sec(ts14, d->now);
    if (age < 0) {
        return -1;
    }
    const long into = age - d->since;
    return (into <= 0) ? 0 : (into <= DAY_SEC) ? 1 : -1;
}

/* A record: "NN,YYYY-MM-DD,HH:MM,...,signal,battery" (TRG and TWS alike: the last two fields) */
void health_day_record(const char *record, bool sendable, bool late, void *ctx)
{
    health_day_t *d = (health_day_t *)ctx;
    if (strlen(record) < 20 || record[2] != ',' || record[7] != '-' || record[16] != ':') {
        return;
    }
    char ts[16];
    snprintf(ts, sizeof(ts), "%.4s%.2s%.2s%.2s%.2s00", record + 3, record + 8, record + 11, record + 14, record + 17);
    const int which = day_of(d, ts);
    if (which == 0) {
        d->recs_today += sendable;
        d->late_today += (sendable && late);
        return;
    }
    if (which != 1) {
        return;
    }
    const int hm = two(ts + 8) * 60 + two(ts + 10);
    if (!d->day[0] && hm < 8 * 60 + 45) {
        memcpy(d->day, ts, 8);          /* A time before 08:45 is on the close date itself */
    }
    if (sendable) {
        d->recs++;
        d->late += late;
    }
    const char *bat = strrchr(record, ',');
    const char *sig = bat;
    while (sig > record && sig[-1] != ',') {
        sig--;
    }
    const int sig_dbm = atoi(sig);
    if (sig_dbm == -110 || sig_dbm == -112) {
        return;         /* Unit off: the battery is copied from before, not measured */
    }
    const int cv = centivolts(bat + 1);
    if (cv <= 200) {
        return;
    }
    if (cv < d->bmin) {
        d->bmin = cv;
    }
    if (hm >= 10 * 60 && hm <= 15 * 60 + 45) {
        d->bd_sum += cv;
        d->bd_n++;
    } else if (hm >= 22 * 60 || hm <= 3 * 60 + 45) {
        d->bn_sum += cv;
        d->bn_n++;
    }
}

/* An error log entry: "v6.9.61 [2026-11-18 01:31:09 +29s] [ERROR] text" */
void health_day_error(health_day_t *d, const char *entry, uint32_t seq)
{
    const char *when = strchr(entry, '[');
    const char *msg = strstr(entry, "] [ERROR] ");
    if (!when || !msg || strlen(when) < 21 || when[5] != '-' || when[11] != ' ') {
        return;         /* No date (clock not known yet) */
    }
    char ts[16];
    snprintf(ts, sizeof(ts), "%.4s%.2s%.2s%.2s%.2s%.2s", when + 1, when + 6, when + 9, when + 12, when + 15, when + 18);
    if (day_of(d, ts) != 1) {
        return;
    }
    d->nerr++;
    if (seq >= d->err_seq) {
        d->err_seq = seq;
        clean_copy(d->err, 49, msg + 10);  /* 48 characters */
        size_t n = strlen(d->err);
        while (n > 0 && d->err[n - 1] == '+') {
            d->err[--n] = '\0';
        }
    }
}

static void scan_day(health_day_t *d, const char *now14)
{
    health_day_start(d, now14);
    flash_log_visit_records(health_day_record, d);
    for (uint32_t i = 0; i < ERRLOG_ENTRIES; i++) {
        uint32_t seq = 0;
        const char *e = errlog_entry(i, &seq);
        if (e) {
            health_day_error(d, e, seq);
        }
    }
}

static int avg_cv(long sum, int n)
{
    return (int)((sum + n / 2) / n);
}

static void scan_slots(health_scan_t *s, const char *now14)
{
    uint32_t size = 0;
    health_scan_start(s);
    if (!fw_file_open(SLOT_LOG_FILENAME, &size)) {
        return;
    }
    const uint32_t from = (size > HEALTH_TAIL_BYTES) ? size - HEALTH_TAIL_BYTES : 0;
    bool skip_partial = (from > 0);
    size_t len = 0;
    if (fw_file_seek(from)) {
        int got;
        while ((got = fw_file_read(s_chunk, sizeof(s_chunk) - 1)) > 0) {
            for (int i = 0; i < got; i++) {
                const char c = s_chunk[i];
                if (c == '\n') {
                    s_line[len] = '\0';
                    if (!skip_partial) {
                        health_scan_row(s, s_line, now14);
                    }
                    skip_partial = false;
                    len = 0;
                } else if (c != '\r' && len < sizeof(s_line) - 1) {
                    s_line[len++] = c;
                }
            }
        }
    }
    fw_file_close();
}

/* ---- LPC 7.03: the counts in flash ---- */
#define HF_GUARD_BASE   0x00003000UL    /* Sector 3: blank on every unit (bootloader ends at 0x2720), or none of 4-8 is used */
#define HF_GUARD_SIZE   0x1000UL
#define HF_FIRST_SECTOR 4UL
#define HF_SECTORS      4UL             /* 4-7: erased once in 64 writes, about every 16 h each (96 slots a day) */
#define HF_BASE         0x00004000UL
#define HF_PAGE         256UL
#define HF_PAGES_PER    16UL
#define HF_PAGES        (HF_SECTORS * HF_PAGES_PER)
#define HF_MAGIC        0x31544C48UL    /* 'HLT1' */

typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint16_t wdt;
    uint16_t rst;
    uint32_t dur_sum;   /* Seconds on, scheduled slots since the last report taken */
    uint16_t dur_n;
    uint16_t pad;
    uint32_t crc;       /* Over the fields before it */
} hf_rec_t;

static uint32_t hf_crc(const uint8_t *p, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFUL;
    while (len--) {
        crc ^= *p++;
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1UL)));
        }
    }
    return ~crc;
}

static bool hf_blank(uint32_t addr, uint32_t len)
{
    const uint8_t *p = fw_hal_ptr(addr);
    for (uint32_t i = 0; i < len; i++) {
        if (p[i] != 0xFF) {
            return false;
        }
    }
    return true;
}

static bool hf_usable(void)
{
    return hf_blank(HF_GUARD_BASE, HF_GUARD_SIZE);
}

/* The newest good record into *out (zeroed if none): its page, or -1 */
static int hf_load(hf_rec_t *out)
{
    int best = -1;
    memset(out, 0, sizeof(*out));
    if (!hf_usable()) {
        return -1;
    }
    for (uint32_t i = 0; i < HF_PAGES; i++) {
        hf_rec_t r;
        memcpy(&r, fw_hal_ptr(HF_BASE + i * HF_PAGE), sizeof(r));
        if (r.magic == HF_MAGIC && r.crc == hf_crc((const uint8_t *)&r, offsetof(hf_rec_t, crc)) &&
            (best < 0 || (int32_t)(r.seq - out->seq) > 0)) {
            *out = r;
            best = (int)i;
        }
    }
    if (best < 0) {
        memset(out, 0, sizeof(*out));
    }
    return best;
}

/* Written to the page after the newest; a sector is erased only as the ring enters it, so the newest
 * record (in the sector before) survives a power cut during the erase */
static void hf_save(hf_rec_t *r, int newest)
{
    r->magic = HF_MAGIC;
    r->crc = hf_crc((const uint8_t *)r, offsetof(hf_rec_t, crc));
    uint32_t page = (newest >= 0) ? ((uint32_t)newest + 1U) % HF_PAGES : 0U;
    for (uint32_t tries = 0; tries < HF_PAGES; tries++, page = (page + 1U) % HF_PAGES) {
        const uint32_t addr = HF_BASE + page * HF_PAGE;
        if (page % HF_PAGES_PER == 0U && !hf_blank(addr, HF_PAGES_PER * HF_PAGE)) {
            if (!fw_hal_erase(HF_FIRST_SECTOR + page / HF_PAGES_PER)) {
                return;
            }
        }
        if (!hf_blank(addr, HF_PAGE)) {
            continue;   /* A torn write left this one */
        }
        if (fw_hal_program_page(addr, r, sizeof(*r)) && memcmp(fw_hal_ptr(addr), r, sizeof(*r)) == 0) {
            return;
        }
    }
}

static void hf_change(int wdt_add, int rst_add, uint32_t dur, bool reset)
{
    if (!hf_usable()) {
        return;
    }
    hf_rec_t r;
    const int at = hf_load(&r);
    if (reset) {
        if (at >= 0 && r.wdt == 0 && r.rst == 0 && r.dur_n == 0) {
            return;     /* Nothing to clear: no write */
        }
        r.wdt = r.rst = 0;
        r.dur_sum = 0;
        r.dur_n = 0;
    }
    if (r.wdt < 999 && wdt_add) {
        r.wdt++;
    }
    if (r.rst < 999 && rst_add) {
        r.rst++;
    }
    if (dur > 0 && r.dur_n < 60000U) {
        r.dur_sum += dur;
        r.dur_n++;
    }
    r.seq = (at >= 0) ? r.seq + 1U : 1U;
    r.pad = 0;
    hf_save(&r, at);
}

void health_note_slot(uint32_t seconds_on)
{
    if (seconds_on > 0) {
        hf_change(0, 0, seconds_on, false);
    }
}

/* HEALTH.DAT: "<watchdog restarts> <other fault restarts>" since the last report taken */
static void load_counts(unsigned *wdt, unsigned *rst)
{
    char text[24];
    *wdt = *rst = 0;
    if (storage_state_load(HEALTH_FILENAME, text, sizeof(text))) {
        text_scan(text, "%u %u", wdt, rst);
    }
}

static void save_counts(unsigned wdt, unsigned rst)
{
    char text[24];
    snprintf(text, sizeof(text), "%03u %03u\r\n", wdt > 999 ? 999 : wdt, rst > 999 ? 999 : rst);
    storage_state_save(HEALTH_FILENAME, text);     /* Fixed length: overwritten in place */
}

void health_note_restart(bool watchdog)
{
    unsigned wdt, rst;
    load_counts(&wdt, &rst);
    save_counts(wdt + (watchdog ? 1U : 0U), rst + (watchdog ? 0U : 1U));
    hf_change(watchdog ? 1 : 0, watchdog ? 0 : 1, 0, false);   /* 7.03: and in flash */
}

void health_sent(void)
{
    save_counts(0, 0);
    hf_change(0, 0, 0, true);
}

bool health_hourly(const telemetry_data_t *telem, uint32_t pending, char *out, size_t size)
{
    static health_day_t day;
    char met[12];
    if (!intermcu_rain_close_date(telem->present_time, met, sizeof(met))) {
        return false;
    }
    health_day_start(&day, telem->present_time);
    flash_log_visit_records(health_day_record, &day);
    /* As the daily report: the queue sends oldest first, so what waits is the newest late records */
    const int wait = (pending < (uint32_t)day.late_today) ? (int)pending : day.late_today;
    const int bv = (int)(telem->bat1_volt * 100.0f + 0.5f);
    snprintf(out, size, "%d.%02d,%s,%d,%lu", bv / 100, bv % 100, met, day.recs_today - wait, (unsigned long)pending);
    return true;
}

const char *health_query(const telemetry_data_t *telem, uint32_t pending)
{
    static health_scan_t scan;
    static health_day_t day;
    modem_status_t modem;
    char op[17], ctrl[12], hs[24], gps[28] = "", bd[12] = "", bn[12] = "";
    unsigned wdt, rst;

    scan_slots(&scan, telem->present_time);
    scan_day(&day, telem->present_time);
    /* What is still waiting: the queue sends oldest first, so it is the newest late records. Those of
     * the day now running are the newest; any more are the reported day's. */
    long wait = (long)pending - day.late_today;
    if (wait < 0) {
        wait = 0;
    }
    if (wait > day.late) {
        wait = day.late;
    }
    load_counts(&wdt, &rst);
    hf_rec_t hf;
    const bool hf_ok = (hf_load(&hf) >= 0);
    if (hf_ok) {
        wdt = hf.wdt;   /* 7.03: flash, when it holds them (counted whether or not the card was working) */
        rst = hf.rst;
    }
    sim7600_get_status(&modem);
    clean_copy(op, sizeof(op), modem.carrier);
    clean_copy(ctrl, sizeof(ctrl), fw_app_845_version());

    snprintf(hs, sizeof(hs), "%s%s%s", wdt ? "WDOG." : "", rst ? "CRASH." : "", (wdt || rst) ? "" : "OK");
    if (hs[strlen(hs) - 1] == '.') {
        hs[strlen(hs) - 1] = '\0';
    }

    int32_t lat = 0, lon = 0;
    if (flash_nvram_get_location(&lat, &lon) && (lat != 0 || lon != 0)) {
        snprintf(gps, sizeof(gps), "&gps=%s%ld.%06ld,%s%ld.%06ld", lat < 0 ? "-" : "", labs((long)lat) / 1000000L,
                 labs((long)lat) % 1000000L, lon < 0 ? "-" : "", labs((long)lon) / 1000000L, labs((long)lon) % 1000000L);
    }
    if (day.bd_n) {
        const int v = avg_cv(day.bd_sum, day.bd_n);
        snprintf(bd, sizeof(bd), "&bd=%d.%02d", v / 100, v % 100);
    }
    if (day.bn_n) {
        const int v = avg_cv(day.bn_sum, day.bn_n);
        snprintf(bn, sizeof(bn), "&bn=%d.%02d", v / 100, v % 100);
    }

    const int bv = (int)(telem->bat1_volt * 100.0f + 0.5f);
    const int bmin = (day.bmin < 9999) ? day.bmin : bv;
    /* LPC 7.03: the card's real state (was always sd=1: a unit with a dead card never got here). The time
     * on per slot from SLOTS.CSV while the card works, else from flash; the restart counts from flash (or
     * HEALTH.DAT). With neither (no card, flash not usable) they are left out rather than sent as 0. */
    const bool card = storage_sd_is_ok();
    char from_card[48] = "";
    if (card) {
        snprintf(from_card, sizeof(from_card), "&dur=%ld&rst=%u&wdt=%u", scan.dur_n ? scan.dur_sum / scan.dur_n : 0L, rst, wdt);
    } else if (hf_ok) {
        snprintf(from_card, sizeof(from_card), "&dur=%lu&rst=%u&wdt=%u",
                 hf.dur_n ? (unsigned long)(hf.dur_sum / hf.dur_n) : 0UL, rst, wdt);
    }
    snprintf(s_query, sizeof(s_query),
             "&hs=%s&bv=%d.%02d&bmin=%d.%02d&sig=%d&net=%d&op=%s&day=%s&sent=%ld&bk=%ld%s%s&ne=%d%s%s"
             "&q=%lu%s&sd=%d&ctrl=%s&clk=%ld%s",
             hs, bv / 100, bv % 100, bmin / 100, bmin % 100, modem.csq_dbm, sim7600_slot_network(), op,
             day.day, (long)day.recs - wait, (long)day.late - wait, bd, bn, day.nerr,
             day.err[0] ? "&err=" : "", day.err, (unsigned long)pending,
             from_card, card ? 1 : 0, ctrl, sim7600_last_clock_drift(), gps);
    return s_query;
}
