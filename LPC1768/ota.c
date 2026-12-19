/* Firmware over the air.
 *
 * Only brings the firmware file to the SD card. The file is the same .hex that goes on a card by hand,
 * and it is then checked and installed by the same code as MENU > FIRMWARE UPDATE (fw_update.c, the
 * bootloader's swap, trial and rollback). Nothing here writes to flash.
 *
 * Once a day, after the slot's record has gone, the unit asks the server whether it should run another
 * image. If so it fetches the file in pieces of OTA_PIECE bytes, each with its own CRC, straight onto
 * the card: the file's size on the card is how far the download has got, so a broken download goes on
 * from there at the next slot. The server learns the result from the next check (the running image's
 * CRC, and what the unit says about the one it tried).
 *
 * OTA.DAT on the card: "<file crc> <image crc> <file bytes> <phase>", phase being
 *   D  downloading that file            I  install started for that image
 *   F  that image did not stay (rolled back), or its file was refused: not taken again
 * v6.9.64: then "<why> <n>": why phase F (sent as e=: N no record for 2 h after the install so the
 * unit went back, T another station type, K not a good image, D arrived damaged 3 times), and the
 * damaged downloads (phase D) or slots since the install (phase I) so far.
 * 7.07: then "t<n>", every slot since the install; <n> leaves out those with no network.
 * and the same in lower case (d, i, f) for a CTRL file (v6.9.63, "OTA CTRL" answer): it is sent to the
 * CTRL by the code of MENU > FIRMWARE UPDATE > CTRL (fw_ctrl.c), whose bootloader tries it and goes
 * back to the old one if it doesn't run. One download at a time; the server offers the main board's
 * first.
 *
 * LPC 7.03 (user, 15 Dec 2026: units with a dead SD card never checked in, so they could not be seen or
 * updated). Without a working card:
 *   - the unit still checks in and sends its health report (sd=0, no card figures);
 *   - its OTA state is kept in flash sector 8 (a ring of 256-byte records, ota_fstate_*), written as
 *     a mirror of OTA.DAT whenever the card works too, so a card that dies keeps the state;
 *   - it asks for the image itself (m=f in the check): the server answers "OTA FW" with the binary
 *     image (at most one slot, 128 KB), fetched in the same pieces straight into the staging slot B,
 *     then checked and handed to the bootloader as the card file's copy is (phase L). Slot B itself
 *     says how far it has got (the first erased page), so a broken download goes on at the next slot;
 *     a page that differs from what comes (power cut while writing it, or another image) starts it again.
 * Sector 8 is used only when sector 7 is blank: the bootloader (0x2000, about 2 KB) never reaches it,
 * MIG erases sectors 2-8, so a unit where something else is there keeps the card-only behaviour.
 * 7.07: a CTRL file too (phase l): its .hex, about 60 KB of text, goes into slot B as it is and is checked and
 * sent to the CTRL from there. The server offers it without a card from this version on.
 */
#include "ota.h"
#include "health.h"
#include "user_config.h"
#include "sim7600_driver.h"
#include "storage_log.h"
#include "flash_nvram.h"
#include "fw_update.h"
#include "fw_ctrl.h"
#include "boot/fw_journal.h"
#include "fw_app.h"
#include "hal_power.h"
#include "intermcu_protocol.h"
#include "flash_log.h"
#include "boot/fw_layout.h"
#include "LPC17xx.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "text_scan.h"
#include "office_srv.h"
#include "office_sign.h"

#define OTA_PIECE               1024U   /* The reply (headers + this) must fit the driver's 2 KB buffer */
#define OTA_MAX_FILE            600000UL
#define OTA_STOP_BEFORE_SLOT_S  330     /* No new piece is asked for this close to the next slot */
#define OTA_INSTALL_NEEDS_S     300     /* Check, copy to staging and restart, clear of the next slot */

typedef struct {
    uint32_t file_crc;
    uint32_t image_crc;
    uint32_t size;
    char phase;
    char why;       /* v6.9.64: why phase F, '-' none */
    unsigned n;     /* v6.9.64: phase D: damaged downloads; phase I: slots since the install */
    unsigned total; /* 7.07: phase I: those with no network too (n leaves them out) */
} ota_state_t;
#define OTA_MAX_REFETCH     3   /* v6.9.64: a damaged file is fetched again at most this often */

/* LPC 7.03: OTA state in flash (sector 8) and the card-less download into slot B */
#define OTA_GUARD_BASE      0x00003000UL    /* Sector 3: blank on every unit (bootloader ends at 0x2720), or sector 8 is not used. 7.03: 4-7 hold the health counts (health.c) */
#define OTA_GUARD_SIZE      0x1000UL
#define OTA_FSTATE_SECTOR   8UL
#define OTA_FSTATE_BASE     0x00008000UL
#define OTA_FSTATE_PAGE     256UL
#define OTA_FSTATE_PAGES    16UL            /* 4 KB sector */
#define OTA_FSTATE_MAGIC    0x3153544FUL    /* 'OTS1' */
#define OTA_PAGE            256UL           /* Slot B is written a flash page at a time */
#define OTA_DELIVER_SLOTS   8   /* v6.9.64: new firmware must deliver a record within 2 h, or it goes back */
#define OTA_TRIAL_MAX_SLOTS 80  /* 7.07: slots with no network are not counted in those 8; 20 h in all (under 100) */

/* Static: this runs on the main task's stack, under the slot */
static char s_text[176];   /* v6.9.57: room for the modem's reason */
static char s_path[460];   /* v6.9.60: the check carries the health report; v6.9.63: +cc (worst case ~430); v6.9.64: +w (~12) */
static char s_host[44];
static uint16_t s_port;
static ota_state_t s_st;
static fw_file_info_t s_info;
static portTickType s_slot_boundary;    /* Tick of the next slot boundary */
static bool s_install_ready = false;    /* The whole file is on the card (phase L: in slot B) */

typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint32_t file_crc;
    uint32_t image_crc;
    uint32_t size;
    uint8_t phase;
    uint8_t why;
    uint8_t n;
    uint8_t total;          /* 7.07; 0 in records from before */
    uint32_t crc;           /* Over the fields before it */
    /* 7.07, outside the crc so that an older version still reads the record: OTAHOUR.DAT's slots, for a unit with
     * no card, and the same inverted. 0xFF 0xFF in records from before */
    uint8_t follow, follow_inv;
} ota_frec_t;

/* CRC-32 as zlib's, a bit at a time (no table: a piece is 1 KB) */
static uint32_t ota_crc32(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFUL;
    while (len--) {
        crc ^= *data++;
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1UL)));
        }
    }
    return ~crc;
}

static void ota_log(const char *tag, const char *msg)
{
    storage_log_debug(tag, msg);
}

static bool flash_blank(uint32_t addr, uint32_t len)
{
    const uint8_t *p = fw_hal_ptr(addr);
    for (uint32_t i = 0; i < len; i++) {
        if (p[i] != 0xFF) {
            return false;
        }
    }
    return true;
}

/* Sector 8 may hold the state only if nothing reaches into sector 7 (the bootloader is far below) */
static bool fstate_usable(void)
{
    return flash_blank(OTA_GUARD_BASE, OTA_GUARD_SIZE);   /* 4 KB read: a few hundred microseconds */
}

static bool frec_valid(const ota_frec_t *r)
{
    return r->magic == OTA_FSTATE_MAGIC && r->crc == ota_crc32((const uint8_t *)r, offsetof(ota_frec_t, crc));
}

/* The newest good record, or -1 (index into the ring) */
static int fstate_newest(ota_frec_t *out)
{
    int best = -1;
    for (uint32_t i = 0; i < OTA_FSTATE_PAGES; i++) {
        ota_frec_t r;
        memcpy(&r, fw_hal_ptr(OTA_FSTATE_BASE + i * OTA_FSTATE_PAGE), sizeof(r));
        if (frec_valid(&r) && (best < 0 || (int32_t)(r.seq - out->seq) > 0)) {
            *out = r;
            best = (int)i;
        }
    }
    return best;
}

static bool fstate_load(ota_state_t *o)
{
    ota_frec_t r;
    if (!fstate_usable() || fstate_newest(&r) < 0 || !strchr("DIFdifLl", (char)r.phase) || r.phase == 0) {
        return false;
    }
    o->file_crc = r.file_crc;
    o->image_crc = r.image_crc;
    o->size = r.size;
    o->phase = (char)r.phase;
    o->why = (char)r.why;
    o->n = r.n;
    o->total = r.total;
    return true;
}

static unsigned frec_follow(const ota_frec_t *r)
{
    return (r->follow <= 9U && r->follow_inv == (uint8_t)~r->follow) ? r->follow : 0U;
}

/* Returns what went wrong, to be logged by the caller: the log takes a lock, and the other tasks are held off here */
static const char *fstate_write_held(const ota_state_t *o, int follow)
{
    ota_frec_t now;
    const int at = fstate_newest(&now);
    ota_state_t same;
    if (!o) {
        memset(&same, 0, sizeof(same));
        same.phase = same.why = '-';
        if (at >= 0) {
            same.file_crc = now.file_crc;
            same.image_crc = now.image_crc;
            same.size = now.size;
            same.phase = (char)now.phase;
            same.why = (char)now.why;
            same.n = now.n;
            same.total = now.total;
        }
        o = &same;
    }
    const unsigned had = (at >= 0) ? frec_follow(&now) : 0U;
    const unsigned slots = (follow < 0) ? had : (unsigned)follow;
    if (at >= 0 && now.file_crc == o->file_crc && now.image_crc == o->image_crc && now.size == o->size &&
        now.phase == (uint8_t)o->phase && now.why == (uint8_t)o->why && now.n == (uint8_t)(o->n % 100U) &&
        now.total == (uint8_t)(o->total % 100U) && slots == had) {
        return NULL;
    }
    ota_frec_t r;
    memset(&r, 0, sizeof(r));
    r.magic = OTA_FSTATE_MAGIC;
    r.seq = (at >= 0) ? now.seq + 1U : 1U;
    r.file_crc = o->file_crc;
    r.image_crc = o->image_crc;
    r.size = o->size;
    r.phase = (uint8_t)o->phase;
    r.why = (uint8_t)o->why;
    r.n = (uint8_t)(o->n % 100U);
    r.total = (uint8_t)(o->total % 100U);
    r.crc = ota_crc32((const uint8_t *)&r, offsetof(ota_frec_t, crc));
    r.follow = (uint8_t)slots;
    r.follow_inv = (uint8_t)~r.follow;
    uint32_t page = (at >= 0) ? ((uint32_t)at + 1U) : 0U;
    while (page < OTA_FSTATE_PAGES && !flash_blank(OTA_FSTATE_BASE + page * OTA_FSTATE_PAGE, OTA_FSTATE_PAGE)) {
        page++;     /* A torn write left this one: skip it */
    }
    if (page >= OTA_FSTATE_PAGES) {
        /* Full: the newest is rewritten at the start after the erase (a power cut in between loses it) */
        if (!fw_hal_erase(OTA_FSTATE_SECTOR)) {
            return "OTA: flash state sector would not erase";
        }
        page = 0;
    }
    const uint32_t addr = OTA_FSTATE_BASE + page * OTA_FSTATE_PAGE;
    if (!fw_hal_program_page(addr, &r, sizeof(r)) || memcmp(fw_hal_ptr(addr), &r, sizeof(r)) != 0) {
        return "OTA: flash state write failed";
    }
    return NULL;
}

/* Written only when it changes: each write is a page of a 4 KB sector, erased every 16 writes.
 * o NULL: the state as it is; follow < 0: the slots as they are. Held from the search to the write: SEND STATUS
 * writes from the keypad's job, the slot from the main task */
static void fstate_write(const ota_state_t *o, int follow)
{
    if (!fstate_usable()) {
        return;
    }
    const bool held = fw_flash_hold();
    const char *const wrong = fstate_write_held(o, follow);
    fw_flash_release(held);
    if (wrong) {
        ota_log("ERROR", wrong);
    }
}

static void fstate_save(const ota_state_t *o)
{
    fstate_write(o, -1);
}

static void ota_save(void)
{
    /* Fixed length: the file is overwritten in place. The "t" so that what is left of this line when an older
     * version writes its shorter one over it is never read as a count */
    snprintf(s_text, sizeof(s_text), "%08lX %08lX %07lu %c %c %02u t%02u\r\n", (unsigned long)s_st.file_crc,
             (unsigned long)s_st.image_crc, (unsigned long)s_st.size, s_st.phase, s_st.why, s_st.n % 100U, s_st.total % 100U);
    if (storage_sd_is_ok() && !storage_state_save(OTA_STATE_FILENAME, s_text)) {
        ota_log("ERROR", "OTA: could not write OTA.DAT");
    }
    fstate_save(&s_st);     /* LPC 7.03: kept in flash too, for a card that dies */
}

/* v6.9.66: into *o with its own text buffer, so the keypad check (another task) can read the saved
 * state without touching s_st or s_text, which the main task uses */
static void ota_read_state(ota_state_t *o, char *text, size_t text_size)
{
    unsigned long file_crc = 0, image_crc = 0, size = 0;
    char phase = '-', why = '-';
    unsigned n = 0, total = 0;
    memset(o, 0, sizeof(*o));
    o->phase = '-';
    o->why = '-';
    /* LPC 7.03: the card's OTA.DAT while the card works (every version writes it), else the flash copy */
    if (storage_sd_is_ok() && storage_state_load(OTA_STATE_FILENAME, text, text_size) &&
        text_scan(text, "%8lx %8lx %lu %c %c %u t%2u", &file_crc, &image_crc, &size, &phase, &why, &n, &total) >= 4 &&
        strchr("DIFdifLl", phase) && phase != '\0') {
        o->file_crc = file_crc;
        o->image_crc = image_crc;
        o->size = size;
        o->phase = phase;
        o->why = why;
        o->n = n;
        o->total = total;
        return;
    }
    fstate_load(o);
}

static void ota_load(void)
{
    ota_read_state(&s_st, s_text, sizeof(s_text));
}

static void ota_forget_file(char phase)
{
    if (storage_sd_is_ok()) {
        storage_state_delete(OTA_FILE_FILENAME);
    }
    s_st.phase = phase;
    ota_save();
}

/* v6.9.64: given up, and why (sent with s=3 as e=) */
static void ota_give_up(char phase, char why)
{
    s_st.why = why;
    ota_forget_file(phase);
}

static long seconds_to_slot(void)
{
    return (long)(s_slot_boundary - xTaskGetTickCount()) / (long)configTICK_RATE_HZ;
}

static void ota_progress(const char *stage, unsigned percent)
{
    (void)stage;
    (void)percent;
    hal_power_heartbeat();
    wd_checkin();
}

/* The server's address: this build's, unless the card says otherwise (OTASRV.DAT, SET_OTA_SERVER):
 * "host port worked misses built-in-answered". Only host and port in a file from before 7.07.
 * 7.07 (as the ESP32 units): a wrong address cut the unit off from the office and its updates, and only an
 * SMS could undo it. One that does not answer: the built-in office is asked too (office_srv.h). */
typedef struct {
    char host[44];
    unsigned port, worked;
    osrv_t tries;
} ota_srv_t;

static bool ota_srv_load(ota_srv_t *v, char *text, size_t text_size)
{
    unsigned misses = 0, builtin_ok = 0;
    memset(v, 0, sizeof(*v));
    v->port = OTA_SERVER_PORT;
    if (!storage_state_load(OTA_SERVER_FILENAME, text, text_size) ||
        text_scan(text, "%43s %u %1u %5u %1u", v->host, &v->port, &v->worked, &misses, &builtin_ok) < 1 ||
        !strchr(v->host, '.') || v->port == 0 || v->port > 65535U) {
        return false;
    }
    v->tries.misses = (uint16_t)misses;
    v->tries.builtin_ok = (uint8_t)builtin_ok;
    return true;
}

/* v6.9.66: into the caller's buffers, so the keypad check (another task) never writes s_text, s_host or
 * s_port while the main task uses them (ota_save formats the state in s_text, then saves it).
 * 7.07: returns which was chosen, for ota_server_note() */
typedef enum { SRV_BUILT_IN, SRV_SET, SRV_BUILT_IN_INSTEAD } srv_choice_t;

static srv_choice_t ota_server_into(char *host_out, size_t host_size, uint16_t *port_out, char *text, size_t text_size)
{
    ota_srv_t v;
    const bool custom = ota_srv_load(&v, text, text_size);
    if (custom && !osrv_builtin_turn(&v.tries, v.worked)) {
        snprintf(host_out, host_size, "%s", v.host);
        *port_out = (uint16_t)v.port;
        return SRV_SET;
    }
    snprintf(host_out, host_size, "%s", OTA_SERVER_HOST);
    *port_out = OTA_SERVER_PORT;
    return custom ? SRV_BUILT_IN_INSTEAD : SRV_BUILT_IN;
}

/* 7.07: the hourly question stops after this many in a row with no answer (a SIM that blocks the office would spend
 * most of a minute on it, 24 times a day) until a check or a SEND STATUS gets through */
#define OFFICE_QUIET_AFTER  4
#define OFFICE_NEEDS_S      180     /* Not asked, and no command begun, this close to the next slot */
#define OFFICE_FOLLOW       4       /* Slots that ask after a command or a SEND STATUS */
#define OFFICE_CMD_MAX      4       /* Commands a slot */

/* OTAHOUR.DAT: "<misses> <slots>": questions in a row with no answer, and slots that still ask after a command or a
 * SEND STATUS (somebody is at work on this station). Always 5 characters: written over in place. */
typedef struct {
    unsigned misses, follow;
} office_t;

static void office_load(office_t *o, char *text, size_t text_size)
{
    o->misses = o->follow = 0;
    if (storage_state_load(OFFICE_MISS_FILENAME, text, text_size)) {
        text_scan(text, "%1u %1u", &o->misses, &o->follow);
    } else if (!storage_sd_is_ok()) {
        /* 7.07: no card: the slots from flash; the misses are not kept (asked every hour all the same) */
        ota_frec_t r;
        if (fstate_usable() && fstate_newest(&r) >= 0) {
            o->follow = frec_follow(&r);
        }
    }
}

static void office_save(const office_t *o, char *text, size_t text_size)
{
    snprintf(text, text_size, "%u %u\r\n", o->misses, o->follow);
    if (storage_sd_is_ok()) {
        storage_state_save(OFFICE_MISS_FILENAME, text);
    } else {
        fstate_write(NULL, (int)o->follow);
    }
}

static void office_reached(char *text, size_t text_size)
{
    office_t o;
    office_load(&o, text, text_size);
    if (o.misses != 0) {
        o.misses = 0;
        office_save(&o, text, text_size);
    }
}

/* 7.07: after a try: did the office asked answer as the office does? True: the built-in one is to be asked
 * from now on too. The file is written only when something changed. */
static bool ota_server_note(srv_choice_t asked, bool ok, char *text, size_t text_size)
{
    ota_srv_t v;
    if (asked == SRV_BUILT_IN || !ota_srv_load(&v, text, text_size)) {
        return false;
    }
    const osrv_t before = v.tries;
    const int what = osrv_note(&v.tries, v.worked, asked == SRV_BUILT_IN_INSTEAD, ok);
    if (what == OSRV_DROP) {
        ota_log("OTA", "OTA: the office address that was set never answered, the built-in one does: back to it");
        storage_state_delete(OTA_SERVER_FILENAME);
        return false;
    }
    if (what == OSRV_MARK_WORKED) {
        v.worked = 1;
    }
    if (what == OSRV_MARK_WORKED || v.tries.misses != before.misses || v.tries.builtin_ok != before.builtin_ok) {
        snprintf(text, text_size, OTA_SERVER_FORMAT, v.host, v.port, v.worked, (unsigned)v.tries.misses,
                 (unsigned)v.tries.builtin_ok);
        storage_state_save(OTA_SERVER_FILENAME, text);
    }
    if (what == OSRV_ASK_BUILTIN) {
        office_reached(text, text_size);    /* The hourly question goes to the built-in one now */
        return true;
    }
    return false;
}

/* v6.9.63: a CTRL file. Only with no rain in this slot so far: the CTRL counts nothing while it
 * installs (about 10 s). Sent as MENU > FIRMWARE UPDATE > CTRL sends ctrl.hex (about 70 s); the
 * CTRL then restarts into it and powers this board up again, which confirms it (fw_app.c). */
static void ota_install_ctrl(void)
{
    static telemetry_data_t s_t;
    fw_ctrl_state_t state;
    if (!intermcu_get_telemetry(&s_t) || s_t.rf_live_15m_mm > 0.0f || s_t.rf_15m_mm > 0.0f) {
        ota_log("OTA", "OTA: CTRL install put off: raining");
        return;
    }
    const char *file = (s_st.phase == 'l') ? FW_FILE_IN_SLOT_B : OTA_FILE_FILENAME;
    fw_result_t r = fw_ctrl_check(file, &s_info, ota_progress);
    if (r == FW_OK && s_info.crc32 != s_st.image_crc) {
        r = FW_E_BAD_CRC;
    }
    if (r == FW_OK && !fw_ctrl_query(&state)) {
        ota_log("ERROR", "OTA: CTRL has no bootloader: CTRL file not taken");
        ota_forget_file('f');
        return;
    }
    if (r == FW_OK && state.state == FW_J_TRIAL_BOOT) {
        ota_log("OTA", "OTA: CTRL on trial: install put off");
        return;
    }
    if (r == FW_OK) {
        r = fw_ctrl_send_image(file, &s_info, ota_progress);
        if (r == FW_OK) {
            s_st.phase = 'i';
            ota_save();
            snprintf(s_text, sizeof(s_text), "OTA: CTRL %.16s (%08lX) sent and checked: restarting CTRL",
                     s_info.version, (unsigned long)s_info.crc32);
            ota_log("FW", s_text);
            storage_log_flush();
            fw_ctrl_restart_lpc845();
            vTaskDelay(3000 / portTICK_RATE_MS);    /* The CTRL cuts this board's power as it restarts */
            NVIC_SystemReset();
        }
        if (r == FW_E_LINK) {
            /* The link, not the file: fetched again at the next check (at most twice a day) */
            ota_log("ERROR", "OTA: CTRL did not take the file (link): tried again later");
            ota_forget_file('-');
            return;
        }
    }
    snprintf(s_text, sizeof(s_text), "OTA: CTRL file not installed: %s. Not taken again", fw_update_error_text(r));
    ota_log("ERROR", s_text);
    ota_forget_file('f');
}

static void ota_install_flash(void);

/* The file is whole: check it as a card file is checked, then hand it to the bootloader */
static void ota_install(void)
{
    if (seconds_to_slot() < OTA_INSTALL_NEEDS_S) {
        ota_log("OTA", "File complete: installing after the next slot (too close to it now)");
        return;
    }
    if (s_st.phase == 'd' || s_st.phase == 'l') {
        ota_install_ctrl();
        return;
    }
    if (s_st.phase == 'L') {
        ota_install_flash();
        return;
    }
    fw_result_t r = fw_update_check(OTA_FILE_FILENAME, UNIT_CFG, &s_info, ota_progress);
    char why = '-';
    if (r == FW_OK && s_info.crc32 != s_st.image_crc) {
        r = FW_E_NOT_AN_IMAGE;  /* A good image, but not the one the server named */
    }
    /* v6.9.64: a file damaged on the way or on the card (every line has a checksum, the image a CRC) is
     * fetched again, up to OTA_MAX_REFETCH times, instead of the firmware being refused for good */
    if (r == FW_E_READ || r == FW_E_BAD_LINE || r == FW_E_GAP || r == FW_E_NO_END || r == FW_E_BAD_CRC) {
        if (++s_st.n < OTA_MAX_REFETCH) {
            snprintf(s_text, sizeof(s_text), "OTA: file damaged (%s): fetched again", fw_update_error_text(r));
            ota_log("ERROR", s_text);
            ota_forget_file('D');
            return;
        }
        why = 'D';
    }
    if (r == FW_OK) {
        r = fw_update_stage(OTA_FILE_FILENAME, &s_info, ota_progress);
        if (r == FW_OK) {
            /* Marked only now: a power cut during the copy leaves the download to be tried again */
            s_st.phase = 'I';
            ota_save();
            snprintf(s_text, sizeof(s_text), "OTA: %.16s (%08lX) staged and checked, restarting to install",
                     s_info.version, (unsigned long)s_info.crc32);
            ota_log("FW", s_text);
            storage_log_flush();
            vTaskDelay(1500 / portTICK_RATE_MS);
            NVIC_SystemReset();
        }
    }
    snprintf(s_text, sizeof(s_text), "OTA: file not installed: %s. Not taken again", fw_update_error_text(r));
    ota_log("ERROR", s_text);
    if (why != 'D') {
        why = (r == FW_E_WRONG_PROFILE) ? 'T' : (r == FW_E_FLASH || r == FW_E_JOURNAL) ? 'X' : 'K';
    }
    ota_give_up('F', why);
}

/* ---- LPC 7.03: the image straight into slot B, with no card ---- */

static bool slot_b_erase(void)
{
    for (uint32_t i = 0; i < FW_SLOT_SECTORS; i++) {
        ota_progress("ERASING", 0);
        if (!fw_hal_erase(FW_SLOT_B_SECTOR + i)) {
            return false;
        }
    }
    return flash_blank(FW_SLOT_B_BASE, FW_SLOT_SIZE);
}

/* Where to go on: the piece holding the first erased page (pages are written in order) */
static uint32_t slot_b_resume(uint32_t size)
{
    uint32_t off = 0;
    while (off < size && !flash_blank(FW_SLOT_B_BASE + off, OTA_PAGE)) {
        off += OTA_PAGE;
    }
    return off - (off % OTA_PIECE);
}

/* One piece into slot B at off: 1 written (or already there), 0 a page holds something else, -1 flash fault */
static int slot_b_put(uint32_t off, const uint8_t *data, uint32_t n)
{
    for (uint32_t done = 0; done < n; done += OTA_PAGE) {
        const uint32_t addr = FW_SLOT_B_BASE + off + done;
        const uint32_t k = (n - done < OTA_PAGE) ? (n - done) : OTA_PAGE;
        if (memcmp(fw_hal_ptr(addr), data + done, k) == 0 && flash_blank(addr + k, OTA_PAGE - k)) {
            continue;       /* Already there (a piece fetched again after a break) */
        }
        if (!flash_blank(addr, OTA_PAGE)) {
            return 0;
        }
        if (!fw_hal_program_page(addr, data + done, k) || memcmp(fw_hal_ptr(addr), data + done, k) != 0 ||
            !flash_blank(addr + k, OTA_PAGE - k)) {
            return -1;
        }
    }
    return 1;
}

static void ota_download_flash(const char *stn_id)
{
    uint32_t have = slot_b_resume(s_st.size);
    snprintf(s_text, sizeof(s_text), "OTA: no SD card: downloading %lu bytes into flash, from %lu", (unsigned long)s_st.size,
             (unsigned long)have);
    ota_log("OTA", s_text);
    int bad = 0, restarts = 0;
    unsigned next_note = 0;
    while (have < s_st.size && bad < 3) {
        if (seconds_to_slot() < OTA_STOP_BEFORE_SLOT_S) {
            break;
        }
        hal_power_heartbeat();
        wd_checkin();
        const uint32_t n = (s_st.size - have > OTA_PIECE) ? OTA_PIECE : (s_st.size - have);
        int len = 0, status = 0;
        snprintf(s_path, sizeof(s_path), "/lpc/fw?id=%.12s&c=%08lX&o=%lu&n=%lu", stn_id, (unsigned long)s_st.file_crc,
                 (unsigned long)have, (unsigned long)n);
        const char *body = sim7600_http_get(s_host, s_port, s_path, &len, &status);
        if (body && status == 404) {
            ota_log("OTA", "OTA: the server no longer has that file: download dropped");
            ota_forget_file('-');
            return;
        }
        if (!body || status != 200 || len != (int)n + 10 || body[0] != '@' || body[9] != '\n' ||
            strtoul(body + 1, NULL, 16) != ota_crc32((const uint8_t *)body + 10, n)) {
            bad++;
            continue;
        }
        const int put = slot_b_put(have, (const uint8_t *)body + 10, n);
        if (put != 1) {
            /* A page torn by a power cut, another image's pages, or a flash fault: start again, once */
            ota_log("ERROR", put == 0 ? "OTA: flash holds other data: download starts again"
                                      : "OTA: flash write failed: download starts again");
            if (restarts++ > 0 || !slot_b_erase()) {
                ota_log("ERROR", "OTA: flash write failed again: tried at the next check");
                return;
            }
            have = 0;
            next_note = 0;
            continue;
        }
        bad = 0;
        have += n;
        const unsigned percent = (unsigned)(have / (s_st.size / 100U + 1U));
        if (percent >= next_note) {
            next_note = percent + 20U;
            snprintf(s_text, sizeof(s_text), "OTA: %lu of %lu bytes", (unsigned long)have, (unsigned long)s_st.size);
            ota_log("OTA", s_text);
        }
    }
    if (have < s_st.size) {
        snprintf(s_text, sizeof(s_text), "OTA: stopped at %lu of %lu bytes (%s%.88s): goes on at the next slot",
                 (unsigned long)have, (unsigned long)s_st.size, (bad >= 3) ? "no good reply: " : "next slot is near",
                 (bad >= 3) ? sim7600_http_get_fail_text() : "");
        ota_log("OTA", s_text);
        return;
    }
    s_install_ready = true;
}

/* The whole image is in slot B: checked there as the bootloader will, then handed over */
static void ota_install_flash(void)
{
    fw_file_info_t in_b;
    const bool whole = fw_update_slot_b_info(&in_b) && in_b.crc32 == s_st.image_crc && in_b.length == s_st.size;
    if (whole && in_b.profile != UNIT_CFG) {
        ota_log("ERROR", "OTA: the image in flash is for another station type. Not taken again");
        ota_give_up('F', 'T');
        return;
    }
    if (!whole) {
        if (++s_st.n < OTA_MAX_REFETCH && slot_b_erase()) {
            ota_log("ERROR", "OTA: the image in flash is damaged: fetched again");
            ota_save();
            return;
        }
        ota_log("ERROR", "OTA: the image in flash is damaged again. Not taken again");
        ota_give_up('F', 'D');
        return;
    }
    if (!fw_journal_append(FW_J_PENDING, FW_OP_NONE, 0)) {
        ota_log("ERROR", "OTA: update journal write failed. Not taken again");
        ota_give_up('F', 'X');
        return;
    }
    s_st.phase = 'I';
    ota_save();
    snprintf(s_text, sizeof(s_text), "OTA: %.16s (%08lX) checked in flash, restarting to install", in_b.version,
             (unsigned long)in_b.crc32);
    ota_log("FW", s_text);
    storage_log_flush();
    vTaskDelay(1500 / portTICK_RATE_MS);
    NVIC_SystemReset();
}

static void ota_download(const char *stn_id)
{
    long have = storage_file_size(OTA_FILE_FILENAME);
    if (have < 0 || (uint32_t)have > s_st.size) {
        have = 0;
    }
    if ((uint32_t)have < s_st.size) {
        if (!storage_ota_open(OTA_FILE_FILENAME, (uint32_t)have)) {
            ota_log("ERROR", "OTA: could not open the download file on the card");
            return;
        }
        snprintf(s_text, sizeof(s_text), "OTA: downloading %lu bytes, from %ld", (unsigned long)s_st.size, have);
        ota_log("OTA", s_text);
        int bad = 0;
        unsigned next_note = 0;
        while ((uint32_t)have < s_st.size && bad < 3) {
            if (seconds_to_slot() < OTA_STOP_BEFORE_SLOT_S) {
                break;
            }
            hal_power_heartbeat();
            wd_checkin();
            const uint32_t n = (s_st.size - (uint32_t)have > OTA_PIECE) ? OTA_PIECE : (s_st.size - (uint32_t)have);
            int len = 0, status = 0;
            snprintf(s_path, sizeof(s_path), "/lpc/fw?id=%.12s&c=%08lX&o=%ld&n=%lu", stn_id,
                     (unsigned long)s_st.file_crc, have, (unsigned long)n);
            const char *body = sim7600_http_get(s_host, s_port, s_path, &len, &status);
            if (body && status == 404) {
                /* The office took that file away: start again from the next check */
                storage_ota_close();
                ota_log("OTA", "OTA: the server no longer has that file: download dropped");
                ota_forget_file('-');
                return;
            }
            if (!body || status != 200 || len != (int)n + 10 || body[0] != '@' || body[9] != '\n' ||
                strtoul(body + 1, NULL, 16) != ota_crc32((const uint8_t *)body + 10, n)) {
                bad++;
                continue;
            }
            if (!storage_ota_write(body + 10, n)) {
                ota_log("ERROR", "OTA: card write failed");
                bad = 3;
                break;
            }
            bad = 0;
            have += (long)n;
            const unsigned percent = (unsigned)((uint32_t)have / (s_st.size / 100U + 1U));
            if (percent >= next_note) {
                next_note = percent + 20U;
                snprintf(s_text, sizeof(s_text), "OTA: %ld of %lu bytes", have, (unsigned long)s_st.size);
                ota_log("OTA", s_text);
            }
        }
        storage_ota_close();
        if ((uint32_t)have < s_st.size) {
            snprintf(s_text, sizeof(s_text), "OTA: stopped at %ld of %lu bytes (%s%.88s): goes on at the next slot", have,
                     (unsigned long)s_st.size, (bad >= 3) ? "no good reply: " : "next slot is near",
                     (bad >= 3) ? sim7600_http_get_fail_text() : "");
            ota_log("OTA", s_text);
            return;
        }
    }
    s_install_ready = true;     /* Done by ota_install_step, once the slot has been recorded */
}

void ota_install_step(uint32_t delivered_seq)
{
    if (s_install_ready) {
        s_install_ready = false;
        if (delivered_seq != 0) {
            flash_log_mark_sent(delivered_seq);     /* 7.07: no card says so after the restart: see slot_finished */
        }
        ota_install();
    }
}

static int two_digits(const char *p)
{
    return (p[0] - '0') * 10 + (p[1] - '0');
}

/* v6.9.60: twice a day (night and day). v6.9.62: the health report only with the day one */
static bool check_slot(int slot)
{
    const int offset = (int)(strtoul(flash_nvram_get_station_id(), NULL, 10) % OTA_DAILY_SPREAD_SLOTS);
    return slot == OTA_DAILY_FIRST_SLOT + offset || slot == OTA_NIGHT_FIRST_SLOT + offset;
}

void ota_slot_not_sent(int slot, const char *time14)
{
    /* v6.9.61: the check slot's record didn't go, so neither did the check. Without this the health
     * report was lost until the next half day: the next delivered slot today asks instead. */
    if (!check_slot(slot) || !storage_sd_is_ok() || strlen(time14) < 14) {
        return;
    }
    char text[24];
    if (storage_state_load(OTA_RETRY_FILENAME, text, sizeof(text)) && strncmp(text, time14, 8) == 0) {
        return;     /* Already waiting to ask again today */
    }
    snprintf(text, sizeof(text), "%.8s 1\r\n", time14);
    storage_state_save(OTA_RETRY_FILENAME, text);
    ota_log("OTA", "OTA: check slot not sent: will ask after the next slot that goes");
}

/* v6.9.66: SEND STATUS on the keypad also reaches the office page: this unit's usual check, marked k=1,
 * with what it sees now (battery, signal, network, operator, records waiting, SD card). The office keeps
 * it apart from the daily health report. Only "did the office answer" is used: a firmware offer is left
 * to the slot checks, so the button never starts a download. A technician on site sees at once whether
 * the unit reaches the office server (1958 and 1962 on 23 Nov: running 2 days, never on the page). */
static int s_keypad_result = -1;

int ota_keypad_result(void)
{
    const int r = s_keypad_result;
    s_keypad_result = -1;
    return r;
}

bool ota_keypad_status(const telemetry_data_t *telem, int csq_dbm, int net, const char *carrier)
{
    char op[17];
    size_t n = 0;
    for (const char *p = carrier ? carrier : ""; *p && n < sizeof(op) - 1; p++) {
        if ((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) {
            op[n++] = *p;   /* letters and digits only: it goes in a URL */
        }
    }
    op[n] = '\0';
    /* The server and the saved state, read into our own copies: s_st, s_text, s_host and s_port belong to
     * the main task (it may be installing a downloaded file after its slot) */
    static char host[sizeof(s_host)];
    static char kp_text[64];
    uint16_t port = 0;
    const srv_choice_t asked = ota_server_into(host, sizeof(host), &port, kp_text, sizeof(kp_text));
    static ota_state_t now_st;
    ota_read_state(&now_st, kp_text, sizeof(kp_text));
    const bool failed = (now_st.phase == 'F' || now_st.phase == 'f');
    const bool card = storage_sd_is_ok();
    const uint32_t pending = card ? storage_backlog_get_pending_count() : flash_log_pending_count();   /* 7.03 */
    const int bv = (int)(telem->bat1_volt * 100.0f + 0.5f);
    snprintf(s_path, sizeof(s_path),
             "/lpc/check?id=%.12s&p=%d&cc=%08lX&v=%s&c=%08lX&s=%c&t=%08lX&k=1&bv=%d.%02d&sig=%d&net=%d&op=%s&q=%lu&sd=%d",
             flash_nvram_get_station_id(), (int)UNIT_CFG, (unsigned long)fw_app_ctrl_crc(), FIRMWARE_VERSION,
             (unsigned long)fw_app_running_crc(), (strchr("DdLl", now_st.phase) && now_st.phase) ? '1' : failed ? '3' : '0',
             (unsigned long)(failed ? now_st.image_crc : 0UL), bv / 100, bv % 100, csq_dbm, net, op[0] ? op : "NA",
             (unsigned long)pending, card ? 1 : 0);
    int len = 0, status = 0;
    hal_power_heartbeat();
    const char *body = sim7600_http_get(host, port, s_path, &len, &status);
    const bool ok = body && status == 200 && strstr(body, "OTA ") != NULL;
    sim7600_http_get_close();
    if (ok) {
        ota_log("OTA", "OTA: SEND STATUS: the office answered");
    } else {
        static char text[176];   /* not s_text: the main task may be writing it (install) */
        snprintf(text, sizeof(text), "OTA: SEND STATUS: no answer from %.40s (HTTP %d) %.88s", host, status,
                 sim7600_http_get_fail_text());
        ota_log("OTA", text);
    }
    ota_server_note(asked, ok, kp_text, sizeof(kp_text));
    if (ok) {
        const office_t o = { 0, OFFICE_FOLLOW };    /* The next slots ask for commands */
        office_save(&o, kp_text, sizeof(kp_text));
    }
    s_keypad_result = ok ? 1 : 0;
    return ok;
}

/* Taken in each step: the slot's own copy is from its start, and these need the time left to the next slot */
static telemetry_data_t s_now;

static long seconds_left_at(const char *t)
{
    return (15 - two_digits(t + 10) % 15) * 60 - two_digits(t + 12);
}

/* ---- the hourly question and the office's commands (7.07, user, 19 Dec 2026), as the AIO9 ESP32 units ----
 * Once an hour (the slot by station number), and in the OFFICE_FOLLOW slots after a command or a SEND STATUS:
 *   GET /lpc/cmd?id=&p=&v=&z=<16 hex, new each time>&h=<signature>&u=<battery>,<MET day>,<sent>,<waiting>
 * "CMD NONE", or a command. Its answer goes with the next question, which may bring the next one:
 *   CMD <n> STATUS|GPS|CONFIG|UPDATE                     ->  &a=<n>&r=OK&<field>=<value>...
 *   CMD <n> SET <made at> <HMAC-SHA256> <SMS text>       ->  &a=<n>&r=OK|FAIL&m=<what happened>&g=<signature>
 * The link is plain HTTP: one that changes something is signed for this station and this question (z), so one made
 * up, altered, for another station or recorded earlier is refused (r=BADSIG). It is noted on the card before it
 * runs: given again (its answer was lost, or the unit restarted) it is answered, not run again.
 * Asked also when this slot's record was not delivered, and by a stopped unit: a wrong server setting or a STOP
 * from the office can be undone from there. */
static bool s_update_asked = false;     /* "Check for update now": ota_slot_step, same slot */
static char s_id[12], s_z[17], s_sig[65];
static char s_said[300];                /* A text to sign, or the note of the last command */
static char s_answer[300], s_msg[160];

static bool office_hour(int slot)
{
    return (unsigned)(slot + 96) % 4U == (unsigned)(strtoul(flash_nvram_get_station_id(), NULL, 10) % 4U);
}

bool ota_hourly_due(int slot)
{
    office_t o;
    office_load(&o, s_text, sizeof(s_text));
    return (office_hour(slot) || o.follow != 0) && o.misses < OFFICE_QUIET_AFTER && !fw_app_trial_unconfirmed();
}

/* The question into s_path, with a new number in s_z. False: this build has no key */
static bool office_question(void)
{
    snprintf(s_z, sizeof(s_z), "%.10s%06lx", s_now.present_time + 4, (unsigned long)(xTaskGetTickCount() & 0xFFFFFFUL));
    snprintf(s_said, sizeof(s_said), "AIO9Q1|%s|%s", s_id, s_z);
    if (!office_sign(s_said, s_sig)) {
        return false;
    }
    snprintf(s_path, sizeof(s_path), "/lpc/cmd?id=%s&p=%d&v=%s&z=%s&h=%.16s", s_id, (int)UNIT_CFG, FIRMWARE_VERSION, s_z, s_sig);
    return true;
}

static void path_add(const char *text)
{
    const size_t used = strlen(s_path);
    snprintf(s_path + used, sizeof(s_path) - used, "%s", text);
}

#define OFFICE_NOTE_FORMAT  "%010lu %010lu %c %-150.150s\r\n"    /* Fixed length: overwritten in place */
#define OFFICE_NOTE_TEXT    24

/* "SET <made at> <64 hex> <text>": p is after "SET ". asked_z: the number the question had */
static void office_change(unsigned long n, const char *p, const char *asked_z)
{
    char *sig;
    const unsigned long at = strtoul(p, &sig, 10);
    unsigned diff = 1;
    if (*sig == ' ' && strlen(sig) > 66 && sig[65] == ' ' &&
        snprintf(s_said, sizeof(s_said), "AIO9CMD1|%s|%s|%lu|%lu|%s", s_id, asked_z, n, at, sig + 66) < (int)sizeof(s_said) &&
        office_sign(s_said, s_sig)) {
        diff = 0;
        for (int i = 0; i < 64; i++) {
            diff |= (unsigned)(sig[1 + i] ^ s_sig[i]);
        }
    }
    if (diff != 0) {
        ota_log("ERROR", "Office command refused: signature wrong");
        snprintf(s_said, sizeof(s_said), "AIO9BAD1|%lu", n);
        office_sign(s_said, s_sig);
        snprintf(s_text, sizeof(s_text), "&a=%lu&r=BADSIG&gb=%.32s", n, s_sig);
        path_add(s_text);
        return;
    }
    const char *text = sig + 66;
    bool ok = false;
    char *e;
    if (storage_state_load(OFFICE_DONE_FILENAME, s_said, sizeof(s_said)) && strlen(s_said) > OFFICE_NOTE_TEXT &&
        strtoul(s_said, &e, 10) == n && strtoul(e, NULL, 10) == at) {
        ota_log("OTA", "Office command done already: answered again");
        ok = (s_said[OFFICE_NOTE_TEXT - 2] == 'K');
        snprintf(s_msg, sizeof(s_msg), "%.150s", s_said + OFFICE_NOTE_TEXT);
        for (size_t l = strlen(s_msg); l > 0 && (unsigned char)s_msg[l - 1] <= ' '; l--) {
            s_msg[l - 1] = '\0';
        }
    } else {
        snprintf(s_said, sizeof(s_said), OFFICE_NOTE_FORMAT, n, at, 'F', "NO RESULT: the unit restarted while doing it");
        storage_state_save(OFFICE_DONE_FILENAME, s_said);
        /* With no card the others may run twice; an erase would also take the records made since, so it is
         * noted in the settings sector too */
        const bool erase = (strncmp(text, "ERASE", 5) == 0);
        if (erase && flash_nvram_erase_noted(n, at)) {
            ok = true;
            snprintf(s_msg, sizeof(s_msg), "STN %s ERASE TAKEN BEFORE: not done again", s_id);
        } else if (erase && !flash_nvram_note_erase(n, at)) {
            snprintf(s_msg, sizeof(s_msg), "STN %s NOT ERASED: flash write failed", s_id);
        } else {
            ok = sim7600_office_change(text, s_msg, sizeof(s_msg));
            if (erase && !ok) {
                flash_nvram_note_erase(0, 0);   /* Refused (not this unit's ID): nothing was erased */
            }
            snprintf(s_said, sizeof(s_said), OFFICE_NOTE_FORMAT, n, at, ok ? 'K' : 'F', s_msg);
            storage_state_save(OFFICE_DONE_FILENAME, s_said);
        }
    }
    snprintf(s_text, sizeof(s_text), "&a=%lu&r=%s&m=", n, ok ? "OK" : "FAIL");
    path_add(s_text);
    /* The answer's text, cut where the path would be full: signed as it goes */
    size_t used = strlen(s_path);
    for (char *c = s_msg; *c; c++) {
        if (used + 3 + sizeof("&g=") + 32 > sizeof(s_path)) {
            *c = '\0';
            break;
        }
        const bool plain = (*c >= '0' && *c <= '9') || (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || *c == '.' || *c == '-';
        used += (size_t)snprintf(s_path + used, sizeof(s_path) - used, plain ? "%c" : "%%%02X", (unsigned char)*c);
    }
    snprintf(s_said, sizeof(s_said), "AIO9ANS1|%lu|%lu|%s|%s", n, at, ok ? "OK" : "FAIL", s_msg);
    office_sign(s_said, s_sig);
    snprintf(s_path + used, sizeof(s_path) - used, "&g=%.32s", s_sig);
}

static void office_show(unsigned long n, const char *name, bool delivered, uint32_t pending)
{
    static remote_settings_t r;
    snprintf(s_text, sizeof(s_text), "&a=%lu&r=OK", n);
    if (strcmp(name, "STATUS") == 0) {
        path_add(s_text);
        path_add(health_query(&s_now, pending));
    } else if (strcmp(name, "GPS") == 0) {      /* The saved one, as by SMS: a search is the keypad's */
        path_add(s_text);
        path_add(flash_nvram_get_location(NULL, NULL) ? "&fix=SAVED" : "&fix=NONE");
        path_add(health_query(&s_now, pending));
    } else if (strcmp(name, "CONFIG") == 0) {
        int nums = 0;
        path_add(s_text);
        flash_nvram_get_remote(&r);
        for (int i = 0; i < REMOTE_MAX_NUMBERS; i++) {
            nums += (r.numbers[i][0] != '\0');
        }
        snprintf(s_text, sizeof(s_text), "&unit=" UNIT_NAME "&img=%08lX&mode=%u&srv=%.43s:%u&nums=%d&stop=%d", (unsigned long)fw_app_running_crc(),
                 (unsigned)r.server_mode, s_host, (unsigned)s_port, nums, r.sending_stopped ? 1 : 0);
        path_add(s_text);
        if (r.s2_host[0]) {
            snprintf(s_text, sizeof(s_text), "&s2=%.47s:%u", r.s2_host, (unsigned)r.s2_port);
            path_add(s_text);
        }
    } else if (strcmp(name, "UPDATE") == 0) {
        s_update_asked = delivered;             /* New firmware must deliver a record to stay */
        path_add(s_text);
        path_add(delivered ? "" : "&upd=NO");
    } else {
        snprintf(s_text, sizeof(s_text), "&a=%lu&r=UNKNOWN", n);
        path_add(s_text);
    }
}

void ota_hourly_step(int slot, bool delivered)
{
    static char values[40], asked_z[17];
    office_t o;
    s_update_asked = false;
    if (!ota_hourly_due(slot) || !intermcu_get_telemetry(&s_now) || strlen(s_now.present_time) < 14 ||
        seconds_left_at(s_now.present_time) < OFFICE_NEEDS_S) {
        return;
    }
    snprintf(s_id, sizeof(s_id), "%.11s", flash_nvram_get_station_id());     /* SET_STN_ID may change it below */
    const uint32_t pending = storage_sd_is_ok() ? storage_backlog_get_pending_count() : flash_log_pending_count();
    if (!office_question() || !health_hourly(&s_now, pending, values, sizeof(values))) {
        return;
    }
    path_add("&u=");
    path_add(values);
    office_load(&o, s_text, sizeof(s_text));
    const office_t was = o;
    if (o.follow != 0) {
        o.follow--;
    }
    const srv_choice_t asked = ota_server_into(s_host, sizeof(s_host), &s_port, s_text, sizeof(s_text));
    for (int done = 0;; done++) {
        const char *body = NULL;
        int len = 0, status = 0;
        sim7600_http_get_once(true);
        for (int t = 0; t < (done ? 2 : 1) && !body; t++) {     /* An answer is worth a second try */
            hal_power_heartbeat();
            wd_checkin();
            body = sim7600_http_get(s_host, s_port, s_path, &len, &status);
        }
        sim7600_http_get_once(false);
        const bool ok = body && status == 200 && strncmp(body, "CMD ", 4) == 0;
        snprintf(s_answer, sizeof(s_answer), "%s", ok ? body : "");     /* Before the modem's buffer is used again */
        s_answer[strcspn(s_answer, "\r\n")] = '\0';
        if (!ok) {
            snprintf(s_text, sizeof(s_text), "OTA: hourly values: no answer (HTTP %d) %.88s", status, sim7600_http_get_fail_text());
            ota_log("OTA", s_text);
            o.misses++;
        } else {
            o.misses = 0;
        }
        if (done == 0) {    /* Before a command runs: SET_OTA_SERVER changes the address */
            if (ok) {
                snprintf(s_text, sizeof(s_text), "OTA: hourly values sent: %s", values);
                ota_log("OTA", s_text);
            }
            if (ota_server_note(asked, ok, s_text, sizeof(s_text))) {
                o.misses = 0;       /* The built-in office is asked from now on */
            }
        }
        char *name;
        const unsigned long n = ok ? strtoul(s_answer + 4, &name, 10) : 0;
        if (n == 0 || *name != ' ') {
            break;
        }
        o.follow = OFFICE_FOLLOW;
        if (done >= OFFICE_CMD_MAX || !intermcu_get_telemetry(&s_now) || seconds_left_at(s_now.present_time) < OFFICE_NEEDS_S) {
            ota_log("OTA", "The office has another command: next slot");
            break;
        }
        name++;
        snprintf(s_text, sizeof(s_text), "Office command %lu: %.12s", n, name);
        ota_log("OTA", s_text);
        snprintf(asked_z, sizeof(asked_z), "%s", s_z);
        office_question();          /* Its answer goes with the next question */
        if (strncmp(name, "SET ", 4) == 0) {
            office_change(n, name + 4, asked_z);
        } else {
            office_show(n, name, delivered, pending);
        }
    }
    sim7600_http_get_close();       /* The check after it may go to another address */
    if (o.misses != was.misses || o.follow != was.follow) {
        office_save(&o, s_text, sizeof(s_text));
    }
}

void ota_slot_step(int slot)
{
    const telemetry_data_t *telem = &s_now;
    if (!intermcu_get_telemetry(&s_now)) {
        return;
    }
    const char *stn_id = flash_nvram_get_station_id();
    const char *t = telem->present_time;
    const uint32_t running = fw_app_running_crc();
    const bool asked_now = s_update_asked;      /* 7.07: "Check for update now" on the office page */
    s_update_asked = false;
    bool due = check_slot(slot) || asked_now;

    if (strlen(t) < 14) {
        return;
    }
    /* LPC 7.03: a dead card no longer stops the check (it did: the office never saw the unit again) */
    const bool card = storage_sd_is_ok();
    if (fw_app_trial_unconfirmed()) {
        return;     /* Only just after an install: the report waits until it is confirmed */
    }
    ota_load();
    /* v6.9.57: a failed daily check is tried again at the next slots that day (was: the next day) */
    unsigned retries = 0;
    if (storage_state_load(OTA_RETRY_FILENAME, s_text, sizeof(s_text)) && strncmp(s_text, t, 8) == 0 &&
        s_text[8] == ' ' && s_text[9] >= '1' && s_text[9] <= '0' + OTA_RETRIES) {
        retries = (unsigned)(s_text[9] - '0');
        due = true;
    }
    const bool bench = (storage_file_size(OTA_NOW_FILENAME) >= 0);
    if (!due && !strchr("DIdiLl", s_st.phase) && !bench) {
        return;
    }
    /* v6.9.62: the health report goes once a day, with the day check (12:30 + offset) and its retries
     * (user, 18 Nov: one a day is enough; the night check only asks for firmware). On a bench unit
     * (OTA.NOW) with every check, so a test needn't wait. */
    const bool report = (due && two_digits(t + 8) >= 12) || bench;
    /* v6.9.57: said, not silent (1922 on 17 Nov: a check put off for an hour with nothing in the log).
     * v6.9.60: the twice-daily check (health report, install report) goes anyway: a station with records
     * waiting is the one to see. Only a download waits for them. */
    /* With no card the records waiting are in the flash queue */
    const uint32_t pending = card ? storage_backlog_get_pending_count() : flash_log_pending_count();
    if (!card && due) {
        ota_log("OTA", fstate_usable() ? "OTA: no SD card: checking in, any update goes to flash"
                                       : "OTA: no SD card: checking in (no update: flash sector 8 not free)");
    }
    if (pending != 0 && !report && !asked_now && s_st.phase != 'I' && s_st.phase != 'i') {
        snprintf(s_text, sizeof(s_text), "OTA: check put off: %lu record(s) still to send first", (unsigned long)pending);
        ota_log("OTA", s_text);
        return;
    }
    if (s_st.phase == 'I') {
        /* An install was started: did the new image stay? */
        if (s_st.image_crc == running) {
            ota_log("FW", "OTA: the new firmware is running");
            ota_forget_file('-');
        } else {
            ota_log("ERROR", "OTA: the new firmware did not stay (went back to the old one). Not taken again");
            ota_give_up('F', 'B');
        }
        due = true;     /* Tell the server now */
    }
    uint32_t ctrl_crc = fw_app_ctrl_crc();
    if (ctrl_crc == 0 && (due || bench || s_st.phase == 'd' || s_st.phase == 'l' || s_st.phase == 'i')) {
        /* Not asked yet this boot (a late wake has no hold before +62 s to ask in): asked now, at most
         * 7.5 s if the CTRL is silent. Firmware on trial is confirmed by fw_app.c, not here. */
        static fw_ctrl_state_t s_cs;
        if (fw_ctrl_query(&s_cs) && s_cs.state != FW_J_TRIAL_BOOT) {
            ctrl_crc = s_cs.crc32;
        }
    }
    if (s_st.phase == 'i' && ctrl_crc == 0 && !due && !bench) {
        return;     /* CTRL not answering yet: asked again at the next check slot, not every slot */
    }
    if (s_st.phase == 'i' && ctrl_crc != 0) {
        /* v6.9.63: a CTRL install was started: is the CTRL running it? (Not known yet: asked next slot) */
        if (s_st.image_crc == ctrl_crc) {
            ota_log("FW", "OTA: the new CTRL firmware is running");
            ota_forget_file('-');
        } else {
            ota_log("ERROR", "OTA: the new CTRL firmware did not stay. Not taken again");
            ota_forget_file('f');
        }
        due = true;
    }
    /* v6.9.61: a low battery holds back only a download. The check is one short request on the network
     * the slot already has, and a weak battery is what the office most needs to see (1922 on 17 Nov:
     * 4 of 9 checks dropped at 11.5-11.8 V, the health report with them). The limit is 11.0 V (user,
     * 17 Nov; was 11.8 V): 1922 swings 11.5-13.2 V from slot to slot and would seldom have downloaded. */
    const bool battery_low = (telem->bat1_volt >= BATTERY_SENSE_FAULT_V && telem->bat1_volt < OTA_MIN_BATTERY_V);
    if (battery_low && !report && !due) {     /* due: also set by an install report above */
        ota_log("OTA", "OTA: battery low, not checking for firmware");
        return;
    }
    s_slot_boundary = xTaskGetTickCount() + (portTickType)seconds_left_at(t) * configTICK_RATE_HZ;

    const srv_choice_t asked = ota_server_into(s_host, sizeof(s_host), &s_port, s_text, sizeof(s_text));
    int len = 0, status = 0;
    unsigned long size = 0, file_crc = 0, image_crc = 0;
    /* v6.9.63: cc = the CTRL's running image (0 not known), so the server can offer a CTRL file. s and t
     * cover a CTRL file too: the server tells them apart by the CRC. */
    const bool failed = (s_st.phase == 'F' || s_st.phase == 'f');
    /* v6.9.64: w = can it download now, the same test as after an offer below, so the office page can say
     * why an offered file is not coming instead of "Starting download": 0 ready, b<volts> battery low,
     * q<n> records still to send */
    char wait[16];
    if (battery_low) {
        const int bv = (int)(telem->bat1_volt * 100.0f + 0.5f);
        snprintf(wait, sizeof(wait), "b%d.%02d", bv / 100, bv % 100);
    } else if (pending != 0) {
        snprintf(wait, sizeof(wait), "q%lu", (unsigned long)pending);
    } else {
        snprintf(wait, sizeof(wait), "0");
    }
    /* LPC 7.03: m=f, no card: the image is wanted as it goes into flash (binary), not the card's .hex */
    const bool to_flash = !card && fstate_usable();
    snprintf(s_path, sizeof(s_path), "/lpc/check?id=%.12s&p=%d&cc=%08lX&v=%s&c=%08lX&s=%c&t=%08lX&w=%s%s", stn_id, (int)UNIT_CFG,
             (unsigned long)ctrl_crc, FIRMWARE_VERSION, (unsigned long)running,
             strchr("DdLl", s_st.phase) && s_st.phase ? '1' : failed ? '3' : '0', (unsigned long)(failed ? s_st.image_crc : 0UL),
             wait, to_flash ? "&m=f" : "");
    if (failed && s_st.why != '-') {    /* v6.9.64: why it was given up */
        const size_t used = strlen(s_path);
        snprintf(s_path + used, sizeof(s_path) - used, "&e=%c", s_st.why);
    }
    if (report) {
        const size_t used = strlen(s_path);
        snprintf(s_path + used, sizeof(s_path) - used, "%s", health_query(telem, pending));
    }
    hal_power_heartbeat();
    const char *body = sim7600_http_get(s_host, s_port, s_path, &len, &status);
    const char *answer = (body && status == 200) ? strstr(body, "OTA ") : NULL;
    if (answer && retries != 0) {
        storage_state_delete(OTA_RETRY_FILENAME);   /* Answered: no more tries today */
    }
    if (answer && report) {
        health_sent();
        ota_log("OTA", "OTA: health report sent");
    }
    if (!answer) {
        snprintf(s_text, sizeof(s_text), "OTA: no answer from %.40s (HTTP %d) %.88s", s_host, status,
                 sim7600_http_get_fail_text());
        ota_log("OTA", s_text);
        if (ota_server_note(asked, false, s_text, sizeof(s_text))) {
            due = true;     /* 7.07: the built-in office is asked after the next slot, not in half a day */
            retries = 0;
        }
        if (due) {
            if (retries < OTA_RETRIES) {
                snprintf(s_text, sizeof(s_text), "%.8s %u\r\n", t, retries + 1U);
                storage_state_save(OTA_RETRY_FILENAME, s_text);
                ota_log("OTA", "OTA: will ask again after the next slot");
            } else {
                storage_state_delete(OTA_RETRY_FILENAME);
            }
        }
        goto done;
    }
    ota_server_note(asked, true, s_text, sizeof(s_text));
    office_reached(s_text, sizeof(s_text));
    /* v6.9.63: "OTA CTRL" offers a CTRL file, in the same form as "OTA FW" */
    const bool ctrl = (strncmp(answer, "OTA CTRL ", 9) == 0);
    const char want = ctrl ? (to_flash ? 'l' : 'd') : to_flash ? 'L' : 'D';
    if (text_scan(answer + (ctrl ? 9 : 7), "%lu %8lx %8lx", &size, &file_crc, &image_crc) != 3 ||
        (!ctrl && strncmp(answer, "OTA FW ", 7) != 0)) {
        ota_log("OTA", "OTA: nothing new");
        if (strchr("DdLl", s_st.phase) && s_st.phase) {
            ota_forget_file('-');
        }
    } else if (size < 1000UL || size > OTA_MAX_FILE || image_crc == (ctrl ? ctrl_crc : running) || (ctrl && ctrl_crc == 0)) {
        ota_log("OTA", "OTA: offer ignored (size, or the image already running)");
    } else if ((s_st.phase == 'F' || s_st.phase == 'f') && s_st.image_crc == image_crc) {
        ota_log("OTA", "OTA: the offered firmware failed here before: not taken");
    } else if (!card && !to_flash) {
        ota_log("OTA", "OTA: no SD card and no free flash: not taken");
    } else if (to_flash && size > FW_SLOT_SIZE) {
        /* An office server from before LPC 7.03 offers the card's .hex whatever the unit asks */
        ota_log("OTA", "OTA: no SD card, and the server offered a card file: update the office server");
    } else if (battery_low) {
        ota_log("OTA", "OTA: download put off: battery low");
    } else if (pending != 0) {
        snprintf(s_text, sizeof(s_text), "OTA: download put off: %lu record(s) still to send first", (unsigned long)pending);
        ota_log("OTA", s_text);
    } else {
        if (s_st.phase != want || s_st.file_crc != file_crc || s_st.size != size) {
            if (card) {
                storage_state_delete(OTA_FILE_FILENAME);
            }
            if (to_flash && !slot_b_erase()) {
                /* Slot B holds the old image: erased before anything is written (state saved only after) */
                ota_log("ERROR", "OTA: flash would not erase: tried at the next check");
                goto done;
            }
            s_st.file_crc = file_crc;
            s_st.image_crc = image_crc;
            s_st.size = size;
            s_st.phase = want;
            s_st.why = '-';
            s_st.n = 0;
            s_st.total = 0;
            ota_save();
        }
        if (to_flash) {
            ota_download_flash(stn_id);
        } else {
            ota_download(stn_id);
        }
    }
done:
    sim7600_http_get_close();
}

/* v6.9.64: at the start of every slot. New firmware from OTA (phase I, running, past its boot trial)
 * must deliver a record within OTA_DELIVER_SLOTS slots: the bootloader's trial only proves that it
 * runs and talks to the CTRL, not that it still reaches the server. Otherwise the previous firmware
 * is put back (the bootloader keeps it), so a unit can't be left silent by an update. The first
 * delivered slot ends this (ota_slot_step, phase I -> -).
 * 7.07: a slot with no network is taken off the count again (ota_slot_no_network): a good image went back
 * after 2 h without coverage and was never taken again. OTA_TRIAL_MAX_SLOTS ends a trial that never gets one.
 * Counted at the start all the same, so that a slot the new firmware restarts in counts. */
void ota_slot_begin(void)
{
    if (fw_app_trial_unconfirmed()) {     /* LPC 7.03: with no card too (the state is in flash) */
        return;
    }
    ota_load();
    if (s_st.phase != 'I' || s_st.image_crc != fw_app_running_crc()) {
        return;
    }
    s_st.n++;
    s_st.total++;
    if (s_st.n <= OTA_DELIVER_SLOTS && s_st.total <= OTA_TRIAL_MAX_SLOTS) {
        ota_save();
        return;
    }
    ota_log("ERROR", "OTA: the new firmware delivered no record: going back to the previous one");
    s_st.why = 'N';
    s_st.phase = 'F';
    ota_save();
    if (fw_journal_append(FW_J_REVERT_REQ, FW_OP_NONE, 0)) {
        storage_log_flush();
        vTaskDelay(1500 / portTICK_RATE_MS);
        NVIC_SystemReset();
    }
}

/* 7.07: the modem answered but found no network: not the new firmware's doing */
void ota_slot_no_network(void)
{
    if (fw_app_trial_unconfirmed()) {
        return;
    }
    ota_load();
    if (s_st.phase == 'I' && s_st.n > 0 && s_st.image_crc == fw_app_running_crc()) {
        s_st.n--;
        ota_save();
    }
}
