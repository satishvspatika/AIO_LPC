/* Host test for ota.c: a pretend server, card and clock. Build and run from bench/host_tests.sh.
 * What it proves: when the unit asks at all, that a download ends up byte for byte on the card
 * through bad replies, a lost connection, the slot time limit and a changed or withdrawn file, that
 * an install is started only for a whole, checked file with time to spare, and that an image which
 * did not stay is never taken again. */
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
#include "flash_log.h"
#include "boot/fw_layout.h"
#include "hal_power.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sms_cmd.h"
#include "intermcu_protocol.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_fails = 0, s_checks_run = 0;
#define CHECK(cond) do { s_checks_run++; if (!(cond)) { s_fails++; printf("FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

/* ---- clock ---- */
static uint32_t s_tick = 1000;
static int s_minute = 1, s_second = 10;     /* Time of day at tick s_tick_base */
static uint32_t s_tick_base = 1000;
portTickType xTaskGetTickCount(void) { return s_tick; }
void vTaskDelay(portTickType ticks) { s_tick += ticks; }
static void set_clock(int minute, int second) { s_minute = minute; s_second = second; s_tick_base = s_tick; }

/* ---- unit ---- */
static float s_battery = 12.6f;
static float s_rain_live = 0.0f;     /* v6.9.63: rain so far in this slot (CTRL install waits for none) */
static uint32_t s_running = 0x11111111UL;
static bool s_trial = false, s_sd_ok = true;
static uint32_t s_backlog = 0;
static char s_station[12] = "001922";
bool intermcu_get_telemetry(telemetry_data_t *out)
{
    memset(out, 0, sizeof(*out));
    uint32_t sec = (uint32_t)s_minute * 60U + (uint32_t)s_second + (s_tick - s_tick_base) / 1000U;
    snprintf(out->present_time, sizeof(out->present_time), "2026111713%02u%02u", (unsigned)((sec / 60U) % 60U), (unsigned)(sec % 60U));
    out->bat1_volt = s_battery;
    out->rf_live_15m_mm = s_rain_live;
    return true;
}
const char *flash_nvram_get_station_id(void) { return s_station; }
uint32_t fw_app_running_crc(void) { return s_running; }
/* ---- v6.9.63: the CTRL ---- */
static uint32_t s_ctrl_crc = 0x33333333UL;
static bool s_ctrl_answers = true, s_ctrl_trial = false;
static fw_result_t s_ctrl_send_result = FW_OK;
static bool s_ctrl_from_slot_b = false;
static int s_ctrl_sent = 0, s_ctrl_restarts = 0, s_ctrl_checked = 0;
static bool s_app_knows_ctrl = true;   /* False: not asked during the hold (a late wake) */
uint32_t fw_app_ctrl_crc(void) { return s_app_knows_ctrl ? s_ctrl_crc : 0; }
bool fw_ctrl_query(fw_ctrl_state_t *out)
{
    memset(out, 0, sizeof(*out));
    out->state = s_ctrl_trial ? FW_J_TRIAL_BOOT : FW_J_CONFIRMED; out->crc32 = s_ctrl_crc;
    return s_ctrl_answers;
}
fw_result_t fw_ctrl_send_image(const char *name, const fw_file_info_t *checked, fw_progress_fn progress)
{
    (void)checked; progress("SEND", 10); s_ctrl_from_slot_b = (name == FW_FILE_IN_SLOT_B);
    s_ctrl_sent++; s_tick += 70000;
    return s_ctrl_send_result;
}
void fw_ctrl_restart_lpc845(void) { s_ctrl_restarts++; }
bool fw_app_trial_unconfirmed(void) { return s_trial; }
void wd_checkin(void) {}
void hal_power_heartbeat(void) {}
static jmp_buf s_reset;
static int s_resets = 0;
void NVIC_SystemReset(void) { s_resets++; longjmp(s_reset, 1); }
static int s_revert_reqs = 0, s_pendings = 0;
static bool s_journal_fails = false;
bool fw_journal_append(fw_j_type_t type, fw_op_t op, uint8_t arg)
{
    (void)op; (void)arg;
    if (s_journal_fails) return false;
    if (type == FW_J_REVERT_REQ) s_revert_reqs++;
    if (type == FW_J_PENDING) s_pendings++;
    return true;
}

/* ---- card ---- */
#define FILES 8
static struct { char name[16]; uint8_t *data; uint32_t size; bool used; } s_files[FILES];
static int s_open = -1;
static bool s_card_write_fails = false;
static int file_find(const char *name)
{
    for (int i = 0; i < FILES; i++) if (s_files[i].used && !strcmp(s_files[i].name, name)) return i;
    return -1;
}
static int file_make(const char *name)
{
    int i = file_find(name);
    if (i >= 0) return i;
    for (i = 0; i < FILES; i++) if (!s_files[i].used) {
        s_files[i].used = true; s_files[i].size = 0; s_files[i].data = calloc(1, 700000);
        snprintf(s_files[i].name, sizeof(s_files[i].name), "%s", name);
        return i;
    }
    abort();
}
static void file_set(const char *name, const void *data, uint32_t size)
{
    int i = file_make(name); memcpy(s_files[i].data, data, size); s_files[i].size = size;
}
bool storage_sd_is_ok(void) { return s_sd_ok; }
uint32_t storage_backlog_get_pending_count(void) { return s_backlog; }
void storage_log_flush(void) {}
static char s_log[8192];
static int s_held_now(void);
void storage_log_debug(const char *tag, const char *msg)
{
    size_t n = strlen(s_log);
    CHECK(s_held_now() == 0);       /* The log takes a lock: never with the other tasks held off */
    snprintf(s_log + n, sizeof(s_log) - n, "[%s] %s\n", tag, msg);
    if (getenv("OFFICE_URL")) printf("[%s] %s\n", tag, msg);
}
/* ---- 7.07: the office's commands: the firmware's own change_run (sim7600_driver.c) on pretend settings ---- */
static remote_settings_t s_set = { .numbers = { "9980945474" } };
static int s_erases = 0, s_runs = 0;
static char s_sms_reply[160];
void flash_nvram_get_remote(remote_settings_t *out) { *out = s_set; }
bool flash_nvram_set_remote(const remote_settings_t *in) { s_set = *in; s_runs++; return true; }
static bool s_note_ok = true;
bool flash_nvram_erase_noted(uint32_t n, uint32_t at) { return s_set.erase_n == n && s_set.erase_at == at; }
bool flash_nvram_note_erase(uint32_t n, uint32_t at) { if (s_note_ok) { s_set.erase_n = n; s_set.erase_at = at; } return s_note_ok; }
bool flash_nvram_set_station_id(const char *id) { snprintf(s_station, sizeof(s_station), "%s", id); s_runs++; return true; }
bool flash_nvram_get_location(int32_t *lat, int32_t *lon) { (void)lat; (void)lon; return true; }
void hal_power_sync_rtc(const char *ts) { (void)ts; s_runs++; }
void intermcu_update_time(const char *ts) { (void)ts; }
bool intermcu_ts14_believable(const char *ts) { (void)ts; return true; }
void data_erase_request(void) { s_erases++; s_runs++; }
#include "change_run.inc"
bool storage_state_load(const char *name, char *out, size_t size)
{
    if (!s_sd_ok) return false;     /* LPC 7.03: as the firmware's, with no card */
    int i = file_find(name);
    if (i < 0 || s_files[i].size == 0) return false;
    uint32_t n = s_files[i].size < size - 1 ? s_files[i].size : (uint32_t)size - 1;
    memcpy(out, s_files[i].data, n); out[n] = 0;
    return true;
}
bool storage_state_save(const char *name, const char *text)
{
    if (!s_sd_ok) return false;
    int i = file_make(name);    /* Overwrites in place, as the firmware's does */
    memcpy(s_files[i].data, text, strlen(text));
    if (s_files[i].size < strlen(text)) s_files[i].size = (uint32_t)strlen(text);
    return true;
}
void storage_state_delete(const char *name)
{
    if (!s_sd_ok) return;
    int i = file_find(name);
    if (i >= 0) { CHECK(i != s_open); free(s_files[i].data); s_files[i].used = false; }
}
long storage_file_size(const char *name)
{
    CHECK(s_open < 0);      /* Shares the firmware file object */
    if (!s_sd_ok) return -1;
    int i = file_find(name);
    return i < 0 ? -1 : (long)s_files[i].size;
}
bool storage_ota_open(const char *name, uint32_t expect)
{
    CHECK(s_open < 0);
    CHECK(s_sd_ok);     /* LPC 7.03: never with no card */
    int i = file_find(name);
    if (expect == 0) { i = file_make(name); s_files[i].size = 0; }
    if (i < 0 || s_files[i].size != expect) return false;
    s_open = i;
    return true;
}
bool storage_ota_write(const void *data, uint32_t len)
{
    CHECK(s_open >= 0);
    if (s_card_write_fails) return false;
    memcpy(s_files[s_open].data + s_files[s_open].size, data, len);
    s_files[s_open].size += len;
    return true;
}
void storage_ota_close(void) { CHECK(s_open >= 0); s_open = -1; }

/* ---- LPC 7.03: flash (sector 7 guard, sector 8 state, slot B) ---- */
static uint8_t s_flash[0x80000];
static int s_programs = 0, s_erases8 = 0, s_slot_b_erases = 0, s_prog_fail_in = 0;
static uint32_t sec_base(uint32_t sec) { return sec < 16 ? sec * 0x1000UL : 0x10000UL + (sec - 16) * 0x8000UL; }
static uint32_t sec_size(uint32_t sec) { return sec < 16 ? 0x1000UL : 0x8000UL; }
const uint8_t *fw_hal_ptr(uint32_t addr) { CHECK(addr < sizeof(s_flash)); return &s_flash[addr]; }
bool fw_hal_erase(uint32_t sec)
{
    CHECK(sec == 8 || (sec >= FW_SLOT_B_SECTOR && sec < FW_SLOT_B_SECTOR + FW_SLOT_SECTORS));    /* Nothing else, ever */
    memset(&s_flash[sec_base(sec)], 0xFF, sec_size(sec));
    if (sec == 8) s_erases8++;
    if (sec == FW_SLOT_B_SECTOR) s_slot_b_erases++;
    return true;
}
bool fw_hal_program(uint32_t addr, const void *src, uint32_t len)
{
    CHECK(len == 256 && addr % 256 == 0);
    CHECK((addr >= 0x8000 && addr < 0x9000) || (addr >= FW_SLOT_B_BASE && addr < FW_SLOT_B_BASE + FW_SLOT_SIZE));
    s_programs++;
    if (s_prog_fail_in > 0 && --s_prog_fail_in == 0) return false;
    const uint8_t *p = src;
    for (uint32_t i = 0; i < len; i++) {
        CHECK(s_flash[addr + i] == 0xFF);       /* Never written over without an erase */
        s_flash[addr + i] &= p[i];
    }
    return true;
}
bool fw_hal_program_page(uint32_t addr, const void *src, uint32_t len)
{
    uint8_t page[256];
    CHECK(len <= sizeof(page));
    memset(page, 0xFF, sizeof(page)); memcpy(page, src, len);
    return fw_hal_program(addr, page, sizeof(page));
}
static int s_held = 0;
bool fw_flash_hold(void) { s_held++; return true; }
void fw_flash_release(bool held) { CHECK(held && s_held == 1); s_held--; }
static uint32_t s_img_profile = UNIT_CFG;
static uint8_t s_fw_bin[131072];
static int s_held_now(void) { return s_held; }
static uint32_t s_bin_size;
bool fw_update_slot_b_info(fw_file_info_t *info)
{
    if (s_bin_size == 0 || memcmp(&s_flash[FW_SLOT_B_BASE], s_fw_bin, s_bin_size)) return false;
    memset(info, 0, sizeof(*info));
    info->crc32 = 0x44440000UL + s_bin_size; info->length = s_bin_size; info->profile = s_img_profile;
    snprintf(info->version, sizeof(info->version), "7.99");
    return true;
}
static uint32_t s_flash_pending = 0;
uint32_t flash_log_pending_count(void) { return s_flash_pending; }
static uint32_t s_marked_sent; static int s_marks;      /* The slot noted as sent before an install restarts the unit */
bool flash_log_mark_sent(uint32_t seq) { s_marked_sent = seq; s_marks++; return true; }
/* The state in flash, read as the firmware does: the newest good record's phase, or '?' */
static char fphase(void)
{
    char best = '?'; uint32_t best_seq = 0; bool any = false;
    for (int i = 0; i < 16; i++) {
        const uint8_t *r = &s_flash[0x8000 + i * 256];
        uint32_t magic, seq, crc; memcpy(&magic, r, 4); memcpy(&seq, r + 4, 4); memcpy(&crc, r + 24, 4);
        uint32_t c = 0xFFFFFFFFUL;
        for (int k = 0; k < 24; k++) { c ^= r[k]; for (int b = 0; b < 8; b++) c = (c >> 1) ^ (0xEDB88320UL & (0UL - (c & 1UL))); }
        if (magic == 0x3153544FUL && ~c == crc && (!any || (int32_t)(seq - best_seq) > 0)) { any = true; best_seq = seq; best = (char)r[20]; }
    }
    return best;
}
static uint32_t first_blank_page(void)
{
    uint32_t off = 0;
    for (; off < FW_SLOT_SIZE; off += 256) { int blank = 1; for (int i = 0; i < 256; i++) if (s_flash[FW_SLOT_B_BASE + off + i] != 0xFF) blank = 0; if (blank) break; }
    return off;
}

/* ---- the update code ---- */
static uint8_t s_fw[400000];   /* What the server offers: the card's .hex, or (LPC 7.03, m=f) the binary */
static uint32_t s_fw_size, s_fw_file_crc, s_fw_image_crc;
static int s_checked = 0, s_staged = 0;
static fw_result_t s_check_result = FW_OK;
static uint32_t s_check_crc_xor = 0;     /* The file holds another image than the one offered */
static uint32_t crc32z(const uint8_t *d, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFUL;
    while (n--) { c ^= *d++; for (int b = 0; b < 8; b++) c = (c >> 1) ^ (0xEDB88320UL & (0UL - (c & 1UL))); }
    return ~c;
}
fw_result_t fw_update_check(const char *name, uint32_t profile, fw_file_info_t *info, fw_progress_fn progress)
{
    (void)profile;
    s_checked++;
    CHECK(s_open < 0);
    progress("CHECK", 50);
    int i = file_find(name);
    if (i < 0) return FW_E_NOT_FOUND;
    if (s_check_result != FW_OK) return s_check_result;
    if (s_files[i].size != s_fw_size || memcmp(s_files[i].data, s_fw, s_fw_size)) return FW_E_BAD_LINE;
    memset(info, 0, sizeof(*info));
    info->crc32 = s_fw_image_crc ^ s_check_crc_xor; info->length = 1; snprintf(info->version, sizeof(info->version), "v9.9.9");
    return FW_OK;
}
fw_result_t fw_update_stage(const char *name, const fw_file_info_t *checked, fw_progress_fn progress)
{
    (void)name; (void)checked; (void)progress;
    s_staged++;
    return FW_OK;
}
const char *fw_update_error_text(fw_result_t r) { (void)r; return "TEST ERROR"; }
fw_result_t fw_ctrl_check(const char *name, fw_file_info_t *info, fw_progress_fn progress)
{
    s_ctrl_checked++;
    if (name == FW_FILE_IN_SLOT_B) {
        info->crc32 = s_fw_image_crc ^ s_check_crc_xor; info->length = 1; snprintf(info->version, sizeof(info->version), "v9.9.9");
        return memcmp(&s_flash[FW_SLOT_B_BASE], s_fw, s_fw_size) ? FW_E_BAD_LINE : FW_OK;
    }
    return fw_update_check(name, 0, info, progress);    /* Same pretend file check */
}

/* ---- server and modem ---- */
static enum { SRV_NONE, SRV_OFFER, SRV_CTRL } s_server = SRV_NONE;
static bool s_server_dead = false;
static bool s_asked_set, s_set_dead = false, s_builtin_dead = false;    /* 7.07: the address set by SMS, the built-in one */
static int s_get_calls = 0, s_check_calls = 0, s_piece_calls = 0, s_closes = 0;
static char s_last_check[512], s_last_hour[512];
static int s_hour_calls = 0;
static bool s_once = false;
void sim7600_http_get_once(bool once) { s_once = once; }
static uint32_t s_lowest_offset;
static int s_fault_every = 0;       /* Every Nth piece request goes wrong, in turn: no reply, bad byte, short */
static int s_fault_kind = 0;
static bool s_all_pieces_bad = false, s_gone = false;
static uint32_t s_piece_ms = 500;
static char s_reply[2100];
static const char *s_command = "";      /* The office's answer to the first s_commands questions */
static int s_commands = 0;
/* The real office page (bench/office_cmd_test.py), with faults on the way */
static bool s_lose = false, s_forge = false, s_replay = false;
static const char *office_get(const char *path, int *len, int *status)
{
    static char cmd[700], last_set[400];
    snprintf(cmd, sizeof(cmd), "curl -s -m 5 '%s%s'", getenv("OFFICE_URL"), path);
    FILE *f = popen(cmd, "r");
    const size_t n = fread(s_reply, 1, sizeof(s_reply) - 1, f);
    s_reply[n] = 0; pclose(f);
    if (s_lose && strstr(path, "&a=")) return NULL;
    char *set = strstr(s_reply, " SET ");
    if (set && s_replay && last_set[0]) snprintf(s_reply, sizeof(s_reply), "%s", last_set);
    else if (set) snprintf(last_set, sizeof(last_set), "%s", s_reply);
    if (set && s_forge) s_reply[strlen(s_reply) - 2] ^= 1;
    *status = 200; *len = (int)strlen(s_reply);
    return s_reply;
}
const char *sim7600_http_get(const char *host, uint16_t port, const char *path, int *len, int *status)
{
    s_asked_set = !strcmp(host, "10.1.2.3");
    CHECK(s_asked_set ? port == 8080 && file_find("OTASRV.DAT") >= 0 : !strcmp(host, OTA_SERVER_HOST) && port == 80);
    CHECK(s_open < 0 || strncmp(path, "/lpc/check", 10));
    CHECK(strlen(path) < 459);
    s_get_calls++;
    *len = 0; *status = 0;
    if (s_server_dead || (s_asked_set ? s_set_dead : s_builtin_dead)) { s_tick += 15000; return NULL; }
    if (!strncmp(path, "/lpc/check?", 11)) {
        s_check_calls++;
        snprintf(s_last_check, sizeof(s_last_check), "%s", path);
        s_tick += 1500;
        if (s_server == SRV_OFFER) snprintf(s_reply, sizeof(s_reply), "OTA FW %lu %08lX %08lX\n", (unsigned long)s_fw_size, (unsigned long)s_fw_file_crc, (unsigned long)s_fw_image_crc);
        else if (s_server == SRV_CTRL) snprintf(s_reply, sizeof(s_reply), "OTA CTRL %lu %08lX %08lX\n", (unsigned long)s_fw_size, (unsigned long)s_fw_file_crc, (unsigned long)s_fw_image_crc);
        else snprintf(s_reply, sizeof(s_reply), "OTA NONE\n");
        *status = 200; *len = (int)strlen(s_reply);
        return s_reply;
    }
    if (!strncmp(path, "/lpc/cmd?", 9)) {       /* 7.07: the hourly question */
        CHECK(s_once);
        s_hour_calls++;
        snprintf(s_last_hour, sizeof(s_last_hour), "%s", path);
        s_tick += 1500;
        if (getenv("OFFICE_URL")) return office_get(path, len, status);
        snprintf(s_reply, sizeof(s_reply), "%s\n", s_hour_calls <= s_commands ? s_command : "CMD NONE"); *status = 200; *len = (int)strlen(s_reply);
        return s_reply;
    }
    CHECK(!s_once);
    unsigned long crc = 0, off = 0, n = 0;
    char id[16];
    CHECK(sscanf(path, "/lpc/fw?id=%15[^&]&c=%8lx&o=%lu&n=%lu", id, &crc, &off, &n) == 4);
    CHECK(!strcmp(id, s_station) && n >= 1 && n <= 1024);
    s_piece_calls++;
    s_tick += s_piece_ms;
    if (off < s_lowest_offset) s_lowest_offset = (uint32_t)off;
    if (s_gone || crc != s_fw_file_crc) { snprintf(s_reply, sizeof(s_reply), "OTA GONE\n"); *status = 404; *len = 9; return s_reply; }
    if (off >= s_fw_size) { snprintf(s_reply, sizeof(s_reply), "OTA END\n"); *status = 416; *len = 8; return s_reply; }
    if (off + n > s_fw_size) n = s_fw_size - off;
    snprintf(s_reply, sizeof(s_reply), "@%08lX\n", (unsigned long)crc32z(s_fw + off, (uint32_t)n));
    memcpy(s_reply + 10, s_fw + off, n); s_reply[10 + n] = 0;
    *status = 200; *len = (int)n + 10;
    if (s_all_pieces_bad || (s_fault_every && (s_piece_calls % s_fault_every) == 0)) {
        switch (s_all_pieces_bad ? 1 : (s_fault_kind++ % 4)) {
        case 0: *len = 0; *status = 0; return NULL;                 /* No reply */
        case 1: s_reply[10 + n / 2] ^= 1; break;                    /* A changed byte */
        case 2: *len -= 3; break;                                   /* Short */
        default: s_reply[0] = '#'; break;                           /* Not a piece */
        }
    }
    return s_reply;
}
void sim7600_http_get_close(void) { s_closes++; }
/* ---- health report ---- */
static int s_health_built = 0, s_health_sent = 0;
static uint32_t s_health_pending = 99;
const char *health_query(const telemetry_data_t *t, uint32_t pending)
{
    (void)t; s_health_built++; s_health_pending = pending;
    return "&hs=OK&bv=12.60&ok=95";
}
void health_sent(void) { s_health_sent++; }
bool health_hourly(const telemetry_data_t *t, uint32_t pending, char *out, size_t size)
{
    (void)t; snprintf(out, size, "12.60,20261118,21,%lu", (unsigned long)pending);
    return true;
}
const char *sim7600_http_get_fail_text(void) { return s_server_dead ? "CIPOPEN: +CIPOPEN: 0,4 ERROR" : ""; }

/* ---- helpers ---- */
static const int DAILY = OTA_DAILY_FIRST_SLOT + 1922 % OTA_DAILY_SPREAD_SLOTS;
static bool step(int slot)      /* true if the unit restarted to install */
{
    s_log[0] = 0;
    const int s_resets_before = s_resets, s_checked_before = s_checked;
    if (setjmp(s_reset)) { s_open = -1; CHECK(s_marked_sent == 77); s_marked_sent = 0; return true; }
    ota_slot_step(slot);
    CHECK(s_open < 0);
    CHECK(s_resets == s_resets_before && s_checked == s_checked_before);   /* Never from inside the slot */
    s_tick += 2000;         /* The slot's bookkeeping */
    const int marks_before = s_marks;
    ota_install_step(77);
    CHECK(s_marks <= marks_before + 1); /* One at most: an install can be refused, the record was delivered all the same */
    return false;
}
static void fresh(void)
{
    for (int i = 0; i < FILES; i++) if (s_files[i].used) { free(s_files[i].data); s_files[i].used = false; }
    s_open = -1; s_tick += 5000; set_clock(1, 10);
    s_battery = 12.6f; s_running = 0x11111111UL; s_trial = false; s_sd_ok = true; s_backlog = 0; s_card_write_fails = false;
    s_server = SRV_NONE; s_server_dead = s_set_dead = s_builtin_dead = false; s_get_calls = s_check_calls = s_piece_calls = s_closes = 0;
    s_fault_every = 0; s_fault_kind = 0; s_all_pieces_bad = false; s_gone = false; s_piece_ms = 500;
    s_health_built = s_health_sent = 0; s_health_pending = 99;
    memset(s_flash, 0xFF, sizeof(s_flash)); s_programs = s_erases8 = s_slot_b_erases = s_prog_fail_in = 0;
    s_img_profile = UNIT_CFG; s_flash_pending = 0; s_pendings = 0; s_journal_fails = false;
    s_checked = s_staged = s_resets = 0; s_check_result = FW_OK; s_lowest_offset = 0xFFFFFFFFUL; s_last_check[0] = 0;
    s_ctrl_crc = 0x33333333UL; s_ctrl_answers = true; s_ctrl_trial = false; s_ctrl_send_result = FW_OK;
    s_ctrl_sent = s_ctrl_restarts = s_ctrl_checked = 0; s_rain_live = 0.0f; s_app_knows_ctrl = true;
}
static void new_firmware(uint32_t size, unsigned seed)
{
    srand(seed);
    for (uint32_t i = 0; i < size; i++) s_fw[i] = (uint8_t)"0123456789ABCDEF:\r\n"[rand() % 19];
    s_fw_size = size; s_fw_file_crc = crc32z(s_fw, size); s_fw_image_crc = 0x22220000UL + seed;
    s_bin_size = 0;
}
/* LPC 7.03: the binary image, as the server sends it to a unit with no card (m=f) */
static void new_binary(uint32_t size, unsigned seed)
{
    srand(seed);
    for (uint32_t i = 0; i < size; i++) s_fw[i] = (uint8_t)rand();
    for (uint32_t i = 0; i < size; i += 777) s_fw[i] = 0xFF;    /* Some 0xFF bytes, as a real image has */
    memset(s_fw + 5000, 0xFF, 1024);                             /* ... and a whole erased-looking piece */
    s_fw_size = size; s_fw_file_crc = crc32z(s_fw, size); s_fw_image_crc = 0x44440000UL + size;
    memcpy(s_fw_bin, s_fw, size); s_bin_size = size;
}
static bool card_has_whole_file(void)
{
    int i = file_find(OTA_FILE_FILENAME);
    return i >= 0 && s_files[i].size == s_fw_size && !memcmp(s_files[i].data, s_fw, s_fw_size);
}
static char phase(void)
{
    char text[64];
    return (storage_state_load(OTA_STATE_FILENAME, text, sizeof(text)) && strlen(text) >= 27) ? text[26] : '?';
}

static int office_unit(void)
{
    char line[80];
    int slot, sent;
    fresh(); s_backlog = 3;
    setvbuf(stdout, NULL, _IOLBF, 0);
    while (fgets(line, sizeof(line), stdin)) {
        if (sscanf(line, "slot %d %d", &slot, &sent) == 2) {
            s_hour_calls = s_runs = 0;
            set_clock(1, 10);
            ota_hourly_step(slot, sent);
            s_check_calls = 0;
            if (sent) ota_slot_step(slot);
            printf("END asked=%d runs=%d stopped=%d mode=%d s2=%s:%u%s erases=%d id=%s checks=%d due=%d\n", s_hour_calls, s_runs, s_set.sending_stopped,
                   s_set.server_mode, s_set.s2_host, (unsigned)s_set.s2_port, s_set.s2_path, s_erases, s_station, s_check_calls, ota_hourly_due(slot + 1));
        }
        s_lose = !strcmp(line, "lose\n"); s_forge = !strcmp(line, "forge\n"); s_replay = !strcmp(line, "replay\n");
        if (!strncmp(line, "card ", 5)) s_sd_ok = line[5] == '1';
    }
    return s_fails ? 1 : 0;
}

int main(void)
{
    if (getenv("OFFICE_URL")) return office_unit();
    new_firmware(340936, 1);

    /* 1. When it asks at all */
    fresh(); CHECK(!step(DAILY + 1)); CHECK(s_get_calls == 0);
    fresh(); CHECK(!step(DAILY)); CHECK(s_check_calls == 1 && s_piece_calls == 0 && s_closes >= 1);
    CHECK(strstr(s_last_check, "id=001922&p=") && strstr(s_last_check, "&v=" FIRMWARE_VERSION "&c=11111111&s=0&t=00000000&w=0"));
    CHECK(file_find(OTA_FILE_FILENAME) < 0);
    fresh(); file_set(OTA_NOW_FILENAME, "", 0); CHECK(!step(3)); CHECK(s_check_calls == 1);
    fresh(); s_battery = 10.8f; CHECK(!step(DAILY + 1)); CHECK(s_get_calls == 0);  /* Ordinary slot, low battery: nothing */
    fresh(); s_battery = 0.2f; CHECK(!step(DAILY)); CHECK(s_check_calls == 1);     /* Broken sense line: allowed */
    fresh(); s_backlog = 2; CHECK(!step(DAILY)); CHECK(s_check_calls == 1 && s_piece_calls == 0);   /* v6.9.60: report goes */
    fresh(); s_trial = true; CHECK(!step(DAILY)); CHECK(s_get_calls == 0);
    fresh(); s_sd_ok = false; CHECK(!step(DAILY)); CHECK(s_check_calls == 1 && strstr(s_last_check, "&m=f"));  /* LPC 7.03 */
    fresh(); s_server_dead = true; CHECK(!step(DAILY)); CHECK(s_check_calls == 0 && s_get_calls == 1 && phase() == '?');
    fresh(); file_set(OTA_SERVER_FILENAME, "10.1.2.3 8080\r\n", 15); CHECK(!step(DAILY)); CHECK(s_check_calls == 1);

    /* 2. A clean download and install, then the report */
    fresh(); s_server = SRV_OFFER;
    CHECK(step(DAILY));
    CHECK(s_resets == 1 && s_checked == 1 && s_staged == 1 && card_has_whole_file() && phase() == 'I');
    CHECK(s_piece_calls == (int)((s_fw_size + 1023) / 1024));
    s_running = s_fw_image_crc; s_tick += 900000; set_clock(16, 10);
    s_server = SRV_NONE;
    CHECK(!step(DAILY + 1));    /* Not its daily slot: it still reports */
    CHECK(s_check_calls == 2 && strstr(s_last_check, "&c=22220001&s=0&t=00000000"));
    CHECK(phase() == '-' && file_find(OTA_FILE_FILENAME) < 0 && strstr(s_log, "new firmware is running"));
    CHECK(!step(DAILY + 2)); CHECK(s_check_calls == 2);

    /* 3. The new image did not stay: said once to the server, never taken again; a newer one is */
    fresh(); s_server = SRV_OFFER;
    CHECK(step(DAILY));
    s_tick += 900000; set_clock(16, 10);
    CHECK(!step(DAILY + 1));
    CHECK(phase() == 'F' && strstr(s_last_check, "&c=11111111&s=3&t=22220001") && file_find(OTA_FILE_FILENAME) < 0);
    CHECK(s_staged == 1 && strstr(s_log, "failed here before"));
    int pieces = s_piece_calls;
    s_tick += 900000; set_clock(1, 10);
    CHECK(!step(DAILY)); CHECK(s_piece_calls == pieces && s_staged == 1 && phase() == 'F');
    new_firmware(200000, 2);
    s_tick += 900000; set_clock(1, 10);
    CHECK(step(DAILY)); CHECK(s_staged == 2 && card_has_whole_file() && phase() == 'I');
    new_firmware(340936, 1);

    /* 4. Bad replies of every kind in between: the file is still exact, nothing is asked twice in vain */
    fresh(); s_server = SRV_OFFER; s_fault_every = 7;
    CHECK(step(DAILY)); CHECK(card_has_whole_file() && s_staged == 1);

    /* 5. Nothing but bad replies: stops after 3, keeps what it has, goes on at the next slot */
    fresh(); s_server = SRV_OFFER; s_all_pieces_bad = true;
    CHECK(!step(DAILY)); CHECK(s_piece_calls == 3 && s_staged == 0 && phase() == 'D');
    s_all_pieces_bad = false; s_tick += 900000; set_clock(1, 10);
    CHECK(step(DAILY + 1)); CHECK(card_has_whole_file());

    /* 6. A slow link: stops in time for the next slot, and goes on from where it was */
    fresh(); s_server = SRV_OFFER; s_piece_ms = 4000;
    CHECK(!step(DAILY));
    int at = file_find(OTA_FILE_FILENAME);
    CHECK(at >= 0 && s_files[at].size > 0 && s_files[at].size < s_fw_size && s_files[at].size % 1024 == 0 && phase() == 'D');
    CHECK(strstr(s_log, "next slot is near") && s_staged == 0);
    {
        telemetry_data_t now; intermcu_get_telemetry(&now);
        int min = (now.present_time[10] - '0') * 10 + (now.present_time[11] - '0');
        int sec = (now.present_time[12] - '0') * 10 + (now.present_time[13] - '0');
        CHECK((15 - min % 15) * 60 - sec >= OTA_STOP_BEFORE_SLOT_S_FOR_TEST - 4 && (15 - min % 15) * 60 - sec <= OTA_STOP_BEFORE_SLOT_S_FOR_TEST);
    }
    uint32_t had = s_files[at].size;
    s_tick += 400000; set_clock(16, 10); s_lowest_offset = 0xFFFFFFFFUL; s_piece_ms = 300;
    CHECK(step(DAILY + 1)); CHECK(s_lowest_offset == had && card_has_whole_file());

    /* 7. File whole but the slot is near: installed after the next slot, with nothing fetched again */
    fresh(); s_server = SRV_OFFER; file_set(OTA_FILE_FILENAME, s_fw, s_fw_size);
    {
        char text[40]; snprintf(text, sizeof(text), "%08lX %08lX %07lu D\r\n", (unsigned long)s_fw_file_crc, (unsigned long)s_fw_image_crc, (unsigned long)s_fw_size);
        file_set(OTA_STATE_FILENAME, text, (uint32_t)strlen(text));
    }
    set_clock(10, 30);
    CHECK(!step(DAILY)); CHECK(s_piece_calls == 0 && s_checked == 0 && s_staged == 0 && card_has_whole_file());
    s_tick += 300000; set_clock(16, 10);
    CHECK(step(DAILY + 1)); CHECK(s_piece_calls == 0 && s_staged == 1);

    /* 8. The office withdraws the file mid-download, or replaces it */
    fresh(); s_server = SRV_OFFER; s_piece_ms = 4000;
    CHECK(!step(DAILY)); CHECK(phase() == 'D');
    s_gone = true; s_tick += 400000; set_clock(16, 10); s_piece_ms = 300;
    CHECK(!step(DAILY + 1)); CHECK(phase() == '-' && file_find(OTA_FILE_FILENAME) < 0 && s_staged == 0);
    fresh(); s_server = SRV_OFFER; s_piece_ms = 4000;
    CHECK(!step(DAILY));
    new_firmware(300000, 3); s_tick += 400000; set_clock(16, 10); s_piece_ms = 300; s_lowest_offset = 0xFFFFFFFFUL;
    CHECK(step(DAILY + 1)); CHECK(s_lowest_offset == 0 && card_has_whole_file());
    new_firmware(340936, 1);
    /* ... or stops offering it */
    fresh(); s_server = SRV_OFFER; s_piece_ms = 4000;
    CHECK(!step(DAILY)); s_server = SRV_NONE; s_tick += 400000; set_clock(16, 10);
    CHECK(!step(DAILY + 1)); CHECK(phase() == '-' && file_find(OTA_FILE_FILENAME) < 0);

    /* 9. A file the update check refuses is dropped and not fetched again */
    fresh(); s_server = SRV_OFFER; s_check_result = FW_E_WRONG_PROFILE;
    CHECK(!step(DAILY)); CHECK(s_staged == 0 && phase() == 'F' && file_find(OTA_FILE_FILENAME) < 0);
    pieces = s_piece_calls; s_tick += 900000; set_clock(1, 10);
    CHECK(!step(DAILY)); CHECK(s_piece_calls == pieces);
    CHECK(strstr(s_last_check, "&s=3&t=22220001") && strstr(s_last_check, "&e=T"));   /* v6.9.64: why */
    /* v6.9.64: a damaged file is fetched again, at most 3 times, then given up as damaged (e=D) */
    fresh(); s_server = SRV_OFFER; s_check_result = FW_E_BAD_LINE;
    CHECK(!step(DAILY)); CHECK(phase() == 'D' && file_find(OTA_FILE_FILENAME) < 0 && strstr(s_log, "fetched again"));
    pieces = s_piece_calls; s_tick += 900000; set_clock(16, 10);
    CHECK(!step(DAILY + 1)); CHECK(s_piece_calls > pieces && phase() == 'D');     /* Fetched again (phase D: every slot) */
    s_tick += 900000; set_clock(31, 10);
    CHECK(!step(DAILY + 2)); CHECK(phase() == 'F');
    pieces = s_piece_calls; s_tick += 900000; set_clock(46, 10);
    CHECK(!step(DAILY + 3)); CHECK(s_piece_calls == pieces);                    /* Not daily: no check */
    s_tick += 900000; set_clock(1, 10);
    CHECK(!step(DAILY)); CHECK(s_piece_calls == pieces && strstr(s_last_check, "&e=D"));
    /* v6.9.64: installed but delivers nothing: back to the previous firmware after 8 slots (e=N) */
    fresh(); s_server = SRV_OFFER;
    CHECK(step(DAILY)); CHECK(phase() == 'I');
    s_running = s_fw_image_crc; s_trial = true;
    ota_slot_begin(); CHECK(s_revert_reqs == 0);                                /* On its boot trial: not counted */
    s_trial = false;
    for (int k = 0; k < 8; k++) ota_slot_begin();
    CHECK(s_revert_reqs == 0 && phase() == 'I');
    if (!setjmp(s_reset)) { ota_slot_begin(); CHECK(0); }
    CHECK(s_revert_reqs == 1 && phase() == 'F' && strstr(s_log, "delivered no record"));
    s_running = 0x11111111UL; s_tick += 900000; set_clock(1, 10);              /* The old firmware is back */
    CHECK(!step(DAILY)); CHECK(strstr(s_last_check, "&s=3&t=22220001") && strstr(s_last_check, "&e=N"));
    /* ... and one that delivers is kept: the first sent slot ends the count */
    fresh(); s_server = SRV_OFFER; s_revert_reqs = 0;
    CHECK(step(DAILY));
    s_running = s_fw_image_crc;
    for (int k = 0; k < 5; k++) ota_slot_begin();
    s_server = SRV_NONE; s_tick += 900000; set_clock(16, 10);
    CHECK(!step(DAILY + 1)); CHECK(phase() == '-');
    for (int k = 0; k < 20; k++) ota_slot_begin();
    CHECK(s_revert_reqs == 0);
    /* The image inside is not the one offered */
    fresh(); s_server = SRV_OFFER; s_check_crc_xor = 0x10;
    CHECK(!step(DAILY)); CHECK(s_checked == 1 && s_staged == 0 && phase() == 'F' && file_find(OTA_FILE_FILENAME) < 0);
    s_check_crc_xor = 0;

    /* 10. Card trouble */
    new_firmware(340936, 1);
    fresh(); s_server = SRV_OFFER; s_card_write_fails = true;
    CHECK(!step(DAILY)); CHECK(s_staged == 0 && phase() == 'D' && strstr(s_log, "card write failed"));
    /* A file on the card longer than the one offered (left by something else): started afresh */
    fresh(); s_server = SRV_OFFER; file_set(OTA_FILE_FILENAME, s_fw, s_fw_size); s_files[file_find(OTA_FILE_FILENAME)].size += 5000;
    {
        char text[40]; snprintf(text, sizeof(text), "%08lX %08lX %07lu D\r\n", (unsigned long)s_fw_file_crc, (unsigned long)s_fw_image_crc, (unsigned long)s_fw_size);
        file_set(OTA_STATE_FILENAME, text, (uint32_t)strlen(text));
    }
    s_lowest_offset = 0xFFFFFFFFUL;
    CHECK(step(DAILY)); CHECK(s_lowest_offset == 0 && card_has_whole_file());
    /* OTA.DAT damaged: treated as no download */
    fresh(); s_server = SRV_NONE; file_set(OTA_STATE_FILENAME, "garbage here, not a state\r\n", 27);
    CHECK(!step(DAILY)); CHECK(s_check_calls == 1 && strstr(s_last_check, "&s=0&t=00000000"));

    /* 11. An offer of what is already running, or of a silly size, is ignored */
    fresh(); s_server = SRV_OFFER; s_running = s_fw_image_crc;
    CHECK(!step(DAILY)); CHECK(s_piece_calls == 0 && phase() == '?');
    fresh(); s_server = SRV_OFFER; { uint32_t keep = s_fw_size; s_fw_size = 700000; CHECK(!step(DAILY)); CHECK(s_piece_calls == 0); s_fw_size = keep; }

    /* 12. v6.9.57: a failed daily check is tried at the next 3 slots that day, then not; the reason is logged */
    fresh(); s_server_dead = true;
    CHECK(!step(DAILY)); CHECK(s_get_calls == 1 && file_find(OTA_RETRY_FILENAME) >= 0);
    CHECK(strstr(s_log, "no answer from") && strstr(s_log, "CIPOPEN: +CIPOPEN: 0,4 ERROR") && strstr(s_log, "ask again"));
    s_tick += 900000; set_clock(16, 10);
    CHECK(!step(DAILY + 1)); CHECK(s_get_calls == 2);
    s_tick += 900000; set_clock(31, 10);
    CHECK(!step(DAILY + 2)); CHECK(s_get_calls == 3);
    s_tick += 900000; set_clock(46, 10);
    CHECK(!step(DAILY + 3)); CHECK(s_get_calls == 4 && file_find(OTA_RETRY_FILENAME) < 0);
    s_tick += 900000; set_clock(1, 10);
    CHECK(!step(DAILY + 4)); CHECK(s_get_calls == 4);
    /* ... and an answer on a retry ends the tries, and takes the offer */
    fresh(); s_server_dead = true;
    CHECK(!step(DAILY)); s_server_dead = false; s_server = SRV_OFFER; s_tick += 900000; set_clock(16, 10);
    CHECK(step(DAILY + 1)); CHECK(s_check_calls == 1 && s_staged == 1 && file_find(OTA_RETRY_FILENAME) < 0);
    /* ... a try left from another day is not taken */
    fresh(); file_set(OTA_RETRY_FILENAME, "20261116 1\r\n", 12);
    CHECK(!step(DAILY + 1)); CHECK(s_get_calls == 0);
    /* ... a check that is not due (OTA.NOW) leaves no tries behind */
    fresh(); s_server_dead = true; file_set(OTA_NOW_FILENAME, "", 0);
    CHECK(!step(DAILY + 1)); CHECK(s_get_calls == 1 && file_find(OTA_RETRY_FILENAME) < 0);
    /* Records still to send: a check that isn't due (OTA.NOW) is put off and says so; the twice-daily
     * check goes (health report), but a download waits for them (v6.9.60) */
    fresh(); s_backlog = 2;     /* A download under way, on an ordinary slot */
    {
        char text[40]; snprintf(text, sizeof(text), "%08lX %08lX %07lu D\r\n", (unsigned long)s_fw_file_crc, (unsigned long)s_fw_image_crc, (unsigned long)s_fw_size);
        file_set(OTA_STATE_FILENAME, text, (uint32_t)strlen(text));
    }
    CHECK(!step(DAILY + 1)); CHECK(s_get_calls == 0 && strstr(s_log, "2 record(s) still to send"));
    fresh(); s_backlog = 2; file_set(OTA_NOW_FILENAME, "", 0); s_server = SRV_OFFER;    /* Bench: checks, reports, no download */
    CHECK(!step(DAILY + 1)); CHECK(s_check_calls == 1 && s_piece_calls == 0 && s_health_built == 1 && strstr(s_log, "download put off"));
    fresh(); s_backlog = 0; CHECK(!step(DAILY + 1)); CHECK(!strstr(s_log, "still to send"));   /* Not due: silent */
    fresh(); s_backlog = 3; s_server = SRV_OFFER;
    CHECK(!step(DAILY)); CHECK(s_check_calls == 1 && s_piece_calls == 0 && s_health_pending == 3 && s_health_sent == 1);
    CHECK(strstr(s_log, "download put off: 3 record(s)") && phase() == '?');
    CHECK(strstr(s_last_check, "&w=q3"));                       /* v6.9.64: the office is told why */
    s_backlog = 0; s_tick += 900000; set_clock(1, 10);
    CHECK(step(OTA_NIGHT_FIRST_SLOT + 1922 % OTA_DAILY_SPREAD_SLOTS)); CHECK(s_staged == 1);   /* Queue empty: taken */
    /* The install report goes with records waiting, too */
    fresh(); s_server = SRV_OFFER; CHECK(step(DAILY)); s_running = s_fw_image_crc; s_server = SRV_NONE;
    s_backlog = 1; s_tick += 900000; set_clock(16, 10);
    CHECK(!step(DAILY + 1)); CHECK(phase() == '-' && s_check_calls == 2 && strstr(s_last_check, "&c=22220001&s=0"));

    /* 13. v6.9.60 health report: at the night and day check slots (and their retries), not on others */
    const int NIGHT = OTA_NIGHT_FIRST_SLOT + 1922 % OTA_DAILY_SPREAD_SLOTS;
    fresh(); CHECK(!step(NIGHT)); CHECK(s_check_calls == 1 && s_health_built == 1 && s_health_sent == 1);
    CHECK(strstr(s_last_check, "&t=00000000&w=0&hs=OK&bv=12.60&ok=95") && strstr(s_log, "health report sent"));
    fresh(); CHECK(!step(DAILY)); CHECK(s_health_built == 1 && s_health_sent == 1);
    fresh(); CHECK(!step(NIGHT + 1)); CHECK(s_get_calls == 0 && s_health_built == 0);
    fresh(); file_set(OTA_NOW_FILENAME, "", 0); CHECK(!step(DAILY + 5)); CHECK(s_check_calls == 1 && s_health_built == 1);
    /* Not answered: not counted as sent, and the retry carries the report again */
    fresh(); s_server_dead = true; CHECK(!step(NIGHT)); CHECK(s_health_built == 1 && s_health_sent == 0);
    s_server_dead = false; s_tick += 900000; set_clock(16, 10);
    CHECK(!step(NIGHT + 1)); CHECK(s_health_built == 2 && s_health_sent == 1);
    /* The install report alone carries no health report */
    fresh(); s_server = SRV_OFFER; CHECK(step(DAILY)); s_running = s_fw_image_crc; s_server = SRV_NONE;
    s_tick += 900000; set_clock(16, 10); s_health_built = 0;
    CHECK(!step(DAILY + 1)); CHECK(s_check_calls == 2 && s_health_built == 0);
    /* 14. v6.9.61: a low battery holds back only the download; the check and health report still go */
    fresh(); s_battery = 10.8f; s_server = SRV_OFFER;
    CHECK(!step(DAILY)); CHECK(s_check_calls == 1 && s_piece_calls == 0 && s_health_sent == 1 && phase() == '?');
    CHECK(strstr(s_log, "download put off: battery low") && strstr(s_log, "health report sent"));
    CHECK(strstr(s_last_check, "&w=b10.80"));                   /* v6.9.64: the office is told why */
    s_battery = 12.4f; s_tick += 900000; set_clock(1, 10);
    CHECK(step(NIGHT)); CHECK(s_staged == 1);                    /* Good battery at the next check: taken */
    /* ... a download under way stops on a low battery at an ordinary slot, goes on at the next good one */
    fresh(); s_server = SRV_OFFER; s_piece_ms = 60000; CHECK(!step(DAILY)); CHECK(phase() == 'D' && s_piece_calls > 0);
    s_piece_ms = 500; s_battery = 10.8f; s_tick += 900000; set_clock(16, 10);
    { int before = s_get_calls; CHECK(!step(DAILY + 1)); CHECK(s_get_calls == before && strstr(s_log, "battery low")); }
    s_battery = 12.4f; s_tick += 900000; set_clock(31, 10);
    CHECK(step(DAILY + 2)); CHECK(card_has_whole_file());
    /* ... the install report goes on a low battery */
    fresh(); s_server = SRV_OFFER; CHECK(step(DAILY)); s_running = s_fw_image_crc; s_server = SRV_NONE;
    s_battery = 10.8f; s_tick += 900000; set_clock(16, 10);
    CHECK(!step(DAILY + 1)); CHECK(phase() == '-' && s_check_calls == 2);

    /* ... 11.0 V is the limit (v6.9.61; was 11.8 V): 11.5 V downloads */
    fresh(); s_battery = 11.5f; s_server = SRV_OFFER; CHECK(step(DAILY)); CHECK(s_staged == 1);
    fresh(); s_battery = 11.0f; s_server = SRV_OFFER; CHECK(step(DAILY)); CHECK(s_staged == 1);
    fresh(); s_battery = 10.99f; s_server = SRV_OFFER; CHECK(!step(DAILY)); CHECK(s_piece_calls == 0 && s_health_sent == 1);

    /* 15. v6.9.61: the check slot's record not delivered: the next delivered slot that day asks, with the report */
    fresh(); ota_slot_not_sent(NIGHT, "20261117013102");
    CHECK(file_find(OTA_RETRY_FILENAME) >= 0 && strstr(s_log, "check slot not sent"));
    CHECK(!step(NIGHT + 1)); CHECK(s_check_calls == 1 && s_health_sent == 1 && file_find(OTA_RETRY_FILENAME) < 0);
    fresh(); ota_slot_not_sent(NIGHT + 1, "20261117014602"); CHECK(file_find(OTA_RETRY_FILENAME) < 0);   /* Not its check slot */
    fresh(); file_set(OTA_RETRY_FILENAME, "20261117 2\r\n", 12); ota_slot_not_sent(DAILY, "20261117133102");
    { char t[24]; CHECK(storage_state_load(OTA_RETRY_FILENAME, t, sizeof(t)) && !strncmp(t, "20261117 2", 10)); }   /* Tries kept */
    fresh(); s_sd_ok = false; ota_slot_not_sent(DAILY, "20261117133102"); CHECK(file_find(OTA_RETRY_FILENAME) < 0);
    s_sd_ok = true;
    /* ... unanswered after that: the usual 3 tries */
    fresh(); ota_slot_not_sent(DAILY, "20261117133102"); s_server_dead = true;
    CHECK(!step(DAILY + 1)); CHECK(s_get_calls == 1 && file_find(OTA_RETRY_FILENAME) >= 0);
    s_tick += 900000; set_clock(16, 10); CHECK(!step(DAILY + 2));
    s_tick += 900000; set_clock(31, 10); CHECK(!step(DAILY + 3)); CHECK(s_get_calls == 3 && file_find(OTA_RETRY_FILENAME) < 0);

    /* 16. v6.9.63: CTRL by OTA. The check says what the CTRL runs (cc), between p and v */
    fresh(); CHECK(!step(DAILY)); CHECK(strstr(s_last_check, "&cc=33333333&v=") && strstr(s_last_check, "id=001922&p="));
    /* A clean CTRL download and install: file to the card, sent to the CTRL, CTRL restarted, phase i */
    fresh(); s_server = SRV_CTRL;
    CHECK(step(DAILY));
    CHECK(card_has_whole_file() && s_ctrl_checked == 1 && s_ctrl_sent == 1 && s_ctrl_restarts == 1 && s_staged == 0 && phase() == 'i');
    CHECK(strstr(s_last_check, "&s=0&t=00000000"));
    /* Next slot: the CTRL runs it, said once, then quiet */
    s_ctrl_crc = s_fw_image_crc; s_server = SRV_NONE; s_tick += 900000; set_clock(16, 10);
    CHECK(!step(DAILY + 1)); CHECK(s_check_calls == 2 && strstr(s_last_check, "&cc=22220001&") && phase() == '-');
    CHECK(strstr(s_log, "new CTRL firmware is running") && file_find(OTA_FILE_FILENAME) < 0);
    CHECK(!step(DAILY + 2)); CHECK(s_check_calls == 2);
    /* The CTRL went back to its old firmware: said with s=3, never taken again */
    fresh(); s_server = SRV_CTRL; CHECK(step(DAILY));
    s_tick += 900000; set_clock(16, 10);
    CHECK(!step(DAILY + 1)); CHECK(phase() == 'f' && strstr(s_last_check, "&s=3&t=22220001") && strstr(s_log, "failed here before"));
    CHECK(s_ctrl_sent == 1);
    /* CTRL's running image not known yet after the restart: the report waits for it */
    fresh(); s_server = SRV_CTRL; CHECK(step(DAILY)); s_ctrl_crc = 0; s_server = SRV_NONE;
    s_tick += 900000; set_clock(16, 10);
    CHECK(!step(DAILY + 1)); CHECK(phase() == 'i');
    s_ctrl_crc = s_fw_image_crc; s_tick += 900000; set_clock(31, 10);
    CHECK(!step(DAILY + 2)); CHECK(phase() == '-');
    /* Not known from the hold (late wake): the check asks the CTRL itself, and the offer is taken */
    fresh(); s_app_knows_ctrl = false; s_server = SRV_CTRL;
    CHECK(step(DAILY)); CHECK(strstr(s_last_check, "&cc=33333333&") && s_ctrl_sent == 1 && phase() == 'i');
    /* ... but not on an ordinary slot with nothing under way */
    fresh(); s_app_knows_ctrl = false; s_ctrl_answers = false; CHECK(!step(DAILY + 1)); CHECK(s_get_calls == 0);
    /* ... and a CTRL that stays silent after the install is asked at check slots only, not every slot */
    fresh(); s_server = SRV_CTRL; CHECK(step(DAILY)); s_ctrl_crc = 0; s_ctrl_answers = false; s_server = SRV_NONE;
    s_tick += 900000; set_clock(16, 10);
    { int before = s_get_calls; CHECK(!step(DAILY + 1)); CHECK(s_get_calls == before && phase() == 'i'); }
    s_tick += 900000; set_clock(1, 10);
    CHECK(!step(DAILY)); CHECK(phase() == 'i' && strstr(s_last_check, "&cc=00000000&"));
        /* Raining: the whole file waits on the card, installed at the next dry slot without fetching again */
    fresh(); s_server = SRV_CTRL; s_rain_live = 0.5f;
    CHECK(!step(DAILY)); CHECK(card_has_whole_file() && s_ctrl_sent == 0 && phase() == 'd' && strstr(s_log, "raining"));
    pieces = s_piece_calls; s_rain_live = 0.0f; s_tick += 900000; set_clock(16, 10);
    CHECK(step(DAILY + 1)); CHECK(s_ctrl_sent == 1 && s_piece_calls == pieces && phase() == 'i');
    /* CTRL on trial: put off. CTRL without a bootloader: not taken */
    fresh(); s_server = SRV_CTRL; s_ctrl_trial = true;
    CHECK(!step(DAILY)); CHECK(s_ctrl_sent == 0 && phase() == 'd');
    fresh(); s_server = SRV_CTRL; s_ctrl_answers = false;
    CHECK(!step(DAILY)); CHECK(s_ctrl_sent == 0 && phase() == 'f' && file_find(OTA_FILE_FILENAME) < 0);
    /* The link failed while sending: fetched again at a later check, not marked failed */
    fresh(); s_server = SRV_CTRL; s_ctrl_send_result = FW_E_LINK;
    CHECK(!step(DAILY)); CHECK(s_ctrl_restarts == 0 && phase() == '-' && file_find(OTA_FILE_FILENAME) < 0);
    /* The CTRL refused the file: not taken again */
    fresh(); s_server = SRV_CTRL; s_ctrl_send_result = FW_E_BAD_CRC;
    CHECK(!step(DAILY)); CHECK(s_ctrl_restarts == 0 && phase() == 'f');
    /* Offer of what the CTRL already runs, or with the CTRL's image not known: ignored */
    fresh(); s_server = SRV_CTRL; s_ctrl_crc = s_fw_image_crc;
    CHECK(!step(DAILY)); CHECK(s_piece_calls == 0 && phase() == '?');
    fresh(); s_server = SRV_CTRL; s_ctrl_crc = 0;
    CHECK(!step(DAILY)); CHECK(s_piece_calls == 0 && strstr(s_last_check, "&cc=00000000&"));
    /* A main-board download under way, then a CTRL offer: the main file is dropped, the CTRL one fetched */
    fresh(); s_server = SRV_OFFER; s_piece_ms = 4000;
    CHECK(!step(DAILY)); CHECK(phase() == 'D');
    s_server = SRV_CTRL; s_piece_ms = 300; s_tick += 400000; set_clock(16, 10); s_lowest_offset = 0xFFFFFFFFUL;
    new_firmware(60000, 4);
    CHECK(step(DAILY + 1)); CHECK(s_lowest_offset == 0 && card_has_whole_file() && phase() == 'i' && s_staged == 0);
    new_firmware(340936, 1);

    /* LPC 7.03: no SD card */
    new_binary(111000, 7);
    /* Checks in all the same, with m=f and the health report; with a card, no m=f */
    fresh(); s_sd_ok = false; CHECK(!step(DAILY));
    CHECK(s_check_calls == 1 && strstr(s_last_check, "&m=f") && s_health_built == 1 && strstr(s_log, "no SD card: checking in"));
    fresh(); CHECK(!step(DAILY)); CHECK(s_check_calls == 1 && !strstr(s_last_check, "&m=f"));
    /* Records waiting in the flash queue hold a download back (and are counted for the report) */
    fresh(); s_sd_ok = false; s_flash_pending = 3; s_server = SRV_OFFER;
    CHECK(!step(DAILY)); CHECK(s_piece_calls == 0 && strstr(s_last_check, "&w=q3") && s_health_pending == 3);
    /* A whole download into slot B, checked there and handed to the bootloader; the state is in flash */
    fresh(); s_sd_ok = false; s_server = SRV_OFFER;
    CHECK(step(DAILY));
    CHECK(s_pendings == 1 && !memcmp(&s_flash[FW_SLOT_B_BASE], s_fw, s_fw_size) && fphase() == 'I' && s_slot_b_erases == 1);
    CHECK(s_piece_calls == (int)((s_fw_size + 1023) / 1024) && strstr(s_log, "checked in flash"));
    /* After the restart: running it, said to the server, state cleared */
    s_running = s_fw_image_crc; s_tick += 900000; set_clock(16, 10); s_server = SRV_NONE;
    CHECK(!step(DAILY + 1)); CHECK(fphase() == '-' && strstr(s_log, "new firmware is running") && s_check_calls == 2);
    /* An install that delivers nothing for 2 h goes back, with no card */
    fresh(); s_sd_ok = false; s_server = SRV_OFFER; CHECK(step(DAILY)); s_running = s_fw_image_crc; s_server = SRV_NONE;
    {
        const int before = s_revert_reqs;
        for (int i = 0; i < 8; i++) ota_slot_begin();
        CHECK(s_revert_reqs == before && fphase() == 'I');
        if (!setjmp(s_reset)) ota_slot_begin();
        CHECK(s_revert_reqs == before + 1 && fphase() == 'F');
    }
    /* A slow link: goes on at the next slot from the piece holding the first page not written */
    fresh(); s_sd_ok = false; s_server = SRV_OFFER; s_piece_ms = 9000;
    CHECK(!step(DAILY)); CHECK(fphase() == 'L' && s_pendings == 0);
    had = first_blank_page();
    CHECK(had > 0 && had < s_fw_size);
    s_tick += 400000; set_clock(16, 10); s_lowest_offset = 0xFFFFFFFFUL; s_piece_ms = 300;
    CHECK(step(DAILY + 1)); CHECK(s_lowest_offset == had - had % 1024 && s_pendings == 1 && s_slot_b_erases == 1);
    /* A page torn by a power cut where it stopped: seen when that piece comes again, started again once */
    fresh(); s_sd_ok = false; s_server = SRV_OFFER; s_piece_ms = 9000;
    CHECK(!step(DAILY)); had = first_blank_page(); s_flash[FW_SLOT_B_BASE + had + 10] = 0x00;
    s_tick += 400000; set_clock(16, 10); s_piece_ms = 300;
    CHECK(step(DAILY + 1)); CHECK(s_pendings == 1 && strstr(s_log, "flash holds other data") && s_slot_b_erases == 2);
    /* A damaged page behind where it got to: found by the install check, fetched again, then installed */
    fresh(); s_sd_ok = false; s_server = SRV_OFFER; s_piece_ms = 9000;
    CHECK(!step(DAILY)); s_flash[FW_SLOT_B_BASE + 300] ^= 0x01;
    s_tick += 400000; set_clock(16, 10); s_piece_ms = 300;
    CHECK(!step(DAILY + 1)); CHECK(s_pendings == 0 && strstr(s_log, "damaged: fetched again") && fphase() == 'L');
    s_tick += 900000; set_clock(1, 10);
    CHECK(step(DAILY)); CHECK(s_pendings == 1);
    /* ... and damaged every time: given up as damaged (e=D) */
    fresh(); s_sd_ok = false; s_server = SRV_OFFER; s_img_profile = UNIT_CFG; s_bin_size = 0;   /* never whole */
    for (int i = 0; i < 3; i++) { s_tick += 900000; set_clock(1, 10); CHECK(!step(DAILY)); }
    CHECK(fphase() == 'F' && strstr(s_log, "damaged again")); s_bin_size = s_fw_size;
    s_tick += 900000; set_clock(1, 10); CHECK(!step(DAILY)); CHECK(strstr(s_last_check, "&e=D"));
    /* A flash write that fails: started again once in the slot, then left for the next check */
    fresh(); s_sd_ok = false; s_server = SRV_OFFER; s_prog_fail_in = 20;
    CHECK(step(DAILY)); CHECK(s_pendings == 1 && strstr(s_log, "flash write failed: download starts again"));
    /* Another image offered part-way: slot B erased, started from 0 */
    fresh(); s_sd_ok = false; s_server = SRV_OFFER; s_piece_ms = 9000; CHECK(!step(DAILY));
    new_binary(100000, 8); s_tick += 400000; set_clock(16, 10); s_piece_ms = 300; s_lowest_offset = 0xFFFFFFFFUL;
    CHECK(step(DAILY + 1)); CHECK(s_lowest_offset == 0 && s_slot_b_erases == 2 && s_pendings == 1);
    new_binary(111000, 7);
    /* An image for another station type: not taken again (e=T) */
    fresh(); s_sd_ok = false; s_server = SRV_OFFER; s_img_profile = UNIT_CFG + 1;
    CHECK(!step(DAILY)); CHECK(fphase() == 'F' && s_pendings == 0);
    s_img_profile = UNIT_CFG; s_tick += 900000; set_clock(1, 10); pieces = s_piece_calls;
    CHECK(!step(DAILY)); CHECK(s_piece_calls == pieces && strstr(s_last_check, "&s=3&") && strstr(s_last_check, "&e=T"));
    /* Journal write fails: not installed, not taken again (e=X) */
    fresh(); s_sd_ok = false; s_server = SRV_OFFER; s_journal_fails = true;
    CHECK(!step(DAILY)); CHECK(fphase() == 'F' && s_resets == 0);
    /* An office server from before LPC 7.03 offers the .hex: not taken, flash untouched */
    new_firmware(340936, 1); fresh(); s_sd_ok = false; s_server = SRV_OFFER;
    CHECK(!step(DAILY)); CHECK(s_piece_calls == 0 && strstr(s_log, "update the office server") && s_slot_b_erases == 0);
    new_binary(111000, 7);
    /* 7.07: a CTRL file with no card: its text into slot B, checked and sent to the CTRL from there */
    new_firmware(61000, 9); fresh(); s_sd_ok = false; s_server = SRV_CTRL;
    CHECK(step(DAILY)); CHECK(s_ctrl_sent == 1 && s_ctrl_from_slot_b && s_ctrl_restarts == 1 && fphase() == 'i' && s_pendings == 0 && s_staged == 0);
    CHECK(!memcmp(&s_flash[FW_SLOT_B_BASE], s_fw, s_fw_size) && s_slot_b_erases == 1);
    s_ctrl_crc = s_fw_image_crc; s_server = SRV_NONE; s_tick += 900000; set_clock(16, 10);
    CHECK(!step(DAILY + 1)); CHECK(fphase() == '-' && strstr(s_log, "new CTRL firmware is running"));
    /* ... stopped part-way: goes on there, and the office is told it is downloading */
    fresh(); s_sd_ok = false; s_server = SRV_CTRL; s_piece_ms = 20000; CHECK(!step(DAILY)); CHECK(fphase() == 'l' && s_ctrl_sent == 0);
    had = first_blank_page(); CHECK(had > 0 && had < s_fw_size);
    s_tick += 400000; set_clock(16, 10); s_piece_ms = 300; s_lowest_offset = 0xFFFFFFFFUL;
    CHECK(step(DAILY + 1)); CHECK(strstr(s_last_check, "&s=1&") && s_lowest_offset == had - had % 1024 && s_ctrl_sent == 1 && s_slot_b_erases == 1);
    /* ... raining: waits, whole, and goes at the next slot */
    fresh(); s_sd_ok = false; s_server = SRV_CTRL; s_rain_live = 0.5f; CHECK(!step(DAILY)); CHECK(fphase() == 'l' && s_ctrl_sent == 0);
    s_rain_live = 0.0f; s_tick += 900000; set_clock(16, 10); CHECK(step(DAILY + 1)); CHECK(s_ctrl_sent == 1 && s_slot_b_erases == 1);
    /* ... the CTRL went back to its old firmware: not taken again */
    s_server = SRV_CTRL; s_tick += 900000; set_clock(31, 10); CHECK(!step(DAILY + 2)); CHECK(fphase() == 'f' && s_ctrl_sent == 1);
    /* ... the link fails: dropped, fetched again at a later check */
    fresh(); s_sd_ok = false; s_server = SRV_CTRL; s_ctrl_send_result = FW_E_LINK; CHECK(!step(DAILY)); CHECK(fphase() == '-' && s_ctrl_restarts == 0);
    /* ... a main-board image part-way in slot B: erased for it */
    new_binary(111000, 7); fresh(); s_sd_ok = false; s_server = SRV_OFFER; s_piece_ms = 9000; CHECK(!step(DAILY)); CHECK(fphase() == 'L');
    new_firmware(61000, 9); s_server = SRV_CTRL; s_tick += 400000; set_clock(16, 10); s_piece_ms = 300;
    CHECK(step(DAILY + 1)); CHECK(s_ctrl_sent == 1 && s_slot_b_erases == 2 && fphase() == 'i');
    new_binary(111000, 7);
    /* Sector 3 not blank (something else is there): checks in without m=f, takes nothing, sector 8 untouched */
    fresh(); s_sd_ok = false; s_flash[0x3100] = 0x12; s_server = SRV_OFFER;
    CHECK(!step(DAILY));
    CHECK(s_check_calls == 1 && !strstr(s_last_check, "&m=f") && s_piece_calls == 0 && s_erases8 == 0 && s_programs == 0);
    /* With a card: the state is mirrored to flash; the card dies mid-download: started again into flash */
    fresh(); new_firmware(340936, 1); s_server = SRV_OFFER; s_piece_ms = 9000;
    CHECK(!step(DAILY)); CHECK(phase() == 'D' && fphase() == 'D');
    new_binary(111000, 7); s_sd_ok = false; s_tick += 400000; set_clock(16, 10); s_piece_ms = 300; s_lowest_offset = 0xFFFFFFFFUL;
    CHECK(step(DAILY + 1)); CHECK(s_lowest_offset == 0 && s_pendings == 1 && fphase() == 'I');
    /* ... and an install from the card leaves phase I in both */
    fresh(); new_firmware(340936, 1); s_server = SRV_OFFER;
    CHECK(step(DAILY)); CHECK(phase() == 'I' && fphase() == 'I' && s_staged == 1);
    new_binary(111000, 7);
    /* The flash state ring: many updates wrap it (sector erased, newest kept), always read back right */
    fresh(); s_sd_ok = false;
    for (unsigned k = 0; k < 8; k++) {
        new_binary(60000 + k * 1000, 20 + k); s_server = SRV_OFFER;
        s_tick += 900000; set_clock(1, 10); CHECK(step(DAILY)); CHECK(fphase() == 'I');
        s_running = s_fw_image_crc; s_server = SRV_NONE;
        s_tick += 900000; set_clock(16, 10); CHECK(!step(DAILY + 1)); CHECK(fphase() == '-');
    }
    CHECK(s_erases8 >= 1 && s_pendings == 8);
    new_binary(111000, 7);

    /* 7.07: an office address that does not answer. Never answered: after 4 tries the built-in one is asked,
     * at the next slot, and once it answers the address is dropped */
    char srv[64];
    telemetry_data_t tel; intermcu_get_telemetry(&tel);
#define SET_ADDRESS() do { snprintf(srv, sizeof(srv), OTA_SERVER_FORMAT, "10.1.2.3", 8080U, 0U, 0U, 0U); file_set(OTA_SERVER_FILENAME, srv, (uint32_t)strlen(srv)); } while (0)
    fresh(); SET_ADDRESS(); s_set_dead = true;
    for (int k = 0; k < 4; k++) { CHECK(!step(DAILY + (k ? 1 : 0))); CHECK(s_get_calls == k + 1 && s_asked_set); }
    CHECK(file_find(OTA_SERVER_FILENAME) >= 0 && file_find(OTA_RETRY_FILENAME) >= 0);
    CHECK(!step(DAILY + 1)); CHECK(s_get_calls == 5 && !s_asked_set && s_check_calls == 1 && file_find(OTA_SERVER_FILENAME) < 0);
    CHECK(!step(DAILY)); CHECK(!s_asked_set && s_check_calls == 2);
    /* ... the built-in one not answering either: in turn, never dropped; the set one answers: kept, marked */
    fresh(); SET_ADDRESS(); s_set_dead = s_builtin_dead = true;
    { int set = 0; for (int k = 0; k < 24; k++) { step(DAILY); set += s_asked_set; } CHECK(set == 14); }
    s_set_dead = false;
    for (int k = 0; k < 2; k++) step(DAILY);
    CHECK(s_check_calls == 1 && file_find(OTA_SERVER_FILENAME) >= 0);
    CHECK(storage_state_load(OTA_SERVER_FILENAME, srv, sizeof(srv)) && !strcmp(srv + 49, " 1 00000 0\r\n"));
    /* One that worked: 12 tries before the built-in one, and it is kept; back at once when it answers again */
    s_set_dead = true; s_builtin_dead = false;
    for (int k = 0; k < 12; k++) { step(DAILY); CHECK(s_asked_set); }
    { int set = 0; for (int k = 0; k < 16; k++) { step(DAILY); set += s_asked_set; } CHECK(set == 2); }
    CHECK(file_find(OTA_SERVER_FILENAME) >= 0);
    s_set_dead = false;
    for (int k = 0; k < 8; k++) step(DAILY);
    CHECK(s_asked_set); step(DAILY); CHECK(s_asked_set);
    /* SEND STATUS on the keypad counts and falls back too */
    fresh(); SET_ADDRESS(); s_set_dead = true;
    for (int k = 0; k < 4; k++) CHECK(!ota_keypad_status(&tel, -70, 2, "BSNL"));
    CHECK(ota_keypad_status(&tel, -70, 2, "BSNL") && !s_asked_set && file_find(OTA_SERVER_FILENAME) < 0);
    /* A file from before 7.07 ("host port") and one that is damaged */
    fresh(); snprintf(srv, sizeof(srv), "%-43s %5u\r\n", "10.1.2.3", 8080U); file_set(OTA_SERVER_FILENAME, srv, 51); step(DAILY);
    CHECK(s_asked_set && s_check_calls == 1);
    fresh(); file_set(OTA_SERVER_FILENAME, "rubbish\r\n", 9); step(DAILY); CHECK(!s_asked_set && s_check_calls == 1);

    /* 7.07: new firmware where there is no network: those slots are not counted, 20 h in all */
    for (int card = 0; card < 2; card++) {
        fresh(); s_sd_ok = card; if (card) new_firmware(340936, 1); s_server = SRV_OFFER;
        CHECK(step(DAILY)); s_running = s_fw_image_crc; s_server = SRV_NONE;
        const int before = s_revert_reqs;
        for (int i = 0; i < 80; i++) { ota_slot_begin(); ota_slot_no_network(); }
        CHECK(s_revert_reqs == before && fphase() == 'I');
        if (!setjmp(s_reset)) ota_slot_begin();
        CHECK(s_revert_reqs == before + 1 && fphase() == 'F');
        /* 60 without network, then 8 with it and nothing delivered: back at the 9th, as before */
        fresh(); s_sd_ok = card; s_server = SRV_OFFER; CHECK(step(DAILY)); s_running = s_fw_image_crc; s_server = SRV_NONE;
        for (int i = 0; i < 60; i++) { ota_slot_begin(); ota_slot_no_network(); }
        for (int i = 0; i < 8; i++) ota_slot_begin();
        CHECK(s_revert_reqs == before + 1);
        if (!setjmp(s_reset)) ota_slot_begin();
        CHECK(s_revert_reqs == before + 2);
        /* ... and delivered after 60 without: kept */
        fresh(); s_sd_ok = card; s_server = SRV_OFFER; CHECK(step(DAILY)); s_running = s_fw_image_crc; s_server = SRV_NONE;
        for (int i = 0; i < 60; i++) { ota_slot_begin(); ota_slot_no_network(); }
        ota_slot_begin(); CHECK(!step(DAILY + 1)); CHECK(fphase() == '-' && s_revert_reqs == before + 2);
        new_binary(111000, 7);
    }
    /* An older version's shorter line written over ours: what is left is not read as a count */
    fresh(); file_set(OTA_STATE_FILENAME, "11111111 11111111 0111000 I - 00 t79\r\n", 38);
    storage_state_save(OTA_STATE_FILENAME, "11111111 11111111 0111000 I - 00\r\n");
    { const int before = s_revert_reqs; for (int i = 0; i < 8; i++) ota_slot_begin(); CHECK(s_revert_reqs == before && phase() == 'I'); }

    /* 7.07: the hourly question: 24 a day, one slot in four by station number (1922: 2) */
    fresh(); s_hour_calls = 0; s_backlog = 3;
    for (int k = 0; k < 96; k++) { set_clock(1, 10); ota_hourly_step(k, true); if (k < 2) CHECK(s_hour_calls == 0); if (k == 2) CHECK(s_hour_calls == 1); }
    CHECK(s_hour_calls == 24 && strstr(s_last_hour, "/lpc/cmd?id=001922&p=") && strstr(s_last_hour, "&v=" FIRMWARE_VERSION "&z=1117130110"));
    CHECK(strstr(s_last_hour, "&u=12.60,20261118,21,3") && strlen(strstr(s_last_hour, "&h=")) == 3 + 16 + strlen("&u=12.60,20261118,21,3"));
    if (getenv("HOUR_PATH")) { FILE *f = fopen(getenv("HOUR_PATH"), "w"); if (f) { fputs(s_last_hour, f); fclose(f); } }
    /* Not on trial, not close to the next slot */
    s_hour_calls = 0; s_trial = true; ota_hourly_step(2, true); s_trial = false; set_clock(12, 30); ota_hourly_step(2, true); CHECK(s_hour_calls == 0);
    set_clock(11, 50); ota_hourly_step(2, true); CHECK(s_hour_calls == 1);
    /* No answer: 4 times, then quiet until a check or SEND STATUS gets through */
    fresh(); s_server_dead = true; for (int k = 0; k < 10; k++) { set_clock(1, 10); ota_hourly_step(2, true); }
    CHECK(s_get_calls == 4);
    s_server_dead = false; set_clock(1, 10); ota_hourly_step(2, true); CHECK(s_get_calls == 4);
    CHECK(ota_keypad_status(&tel, -70, 2, "BSNL")); s_hour_calls = 0; ota_hourly_step(2, true); CHECK(s_hour_calls == 1);
    fresh(); s_server_dead = true; for (int k = 0; k < 5; k++) { set_clock(1, 10); ota_hourly_step(2, true); }
    s_server_dead = false; step(DAILY); s_hour_calls = 0; set_clock(1, 10); ota_hourly_step(2, true); CHECK(s_hour_calls == 1);
    /* ... and a set address that never answered: the built-in one is asked in the fifth hour, then used */
    fresh(); SET_ADDRESS(); s_set_dead = true;
    for (int k = 0; k < 5; k++) { set_clock(1, 10); ota_hourly_step(2, true); CHECK(s_asked_set == (k < 4)); }
    CHECK(file_find(OTA_SERVER_FILENAME) < 0);
    /* 7.07: with no card the 4 slots after a SEND STATUS ask too (kept in flash), then hourly again; what the OTA keeps
     * there is untouched, and each write is one page */
    fresh(); s_sd_ok = false; CHECK(ota_keypad_status(&tel, -70, 2, "BSNL")); s_hour_calls = 0;
    for (int k = 3; k < 9; k++) { set_clock(1, 10); ota_hourly_step(k % 4 == 2 ? 3 : k, true); }
    CHECK(s_hour_calls == 4); { const int w = s_programs; set_clock(1, 10); ota_hourly_step(2, true); CHECK(s_hour_calls == 5 && s_programs == w); }
    fresh(); s_sd_ok = false; s_server = SRV_OFFER; s_piece_ms = 9000; CHECK(!step(DAILY)); CHECK(fphase() == 'L');
    s_server = SRV_NONE; CHECK(ota_keypad_status(&tel, -70, 2, "BSNL") && strstr(s_last_check, "&s=1&") && fphase() == 'L');
    s_hour_calls = 0; set_clock(1, 10); ota_hourly_step(3, true); CHECK(s_hour_calls == 1 && fphase() == 'L'); s_piece_ms = 300;
    /* ... a record from 7.06 (no such field) reads as none */
    fresh(); s_sd_ok = false; CHECK(ota_keypad_status(&tel, -70, 2, "BSNL")); memset(&s_flash[0x8000 + 28], 0xFF, 256 - 28);
    s_hour_calls = 0; set_clock(1, 10); ota_hourly_step(3, true); CHECK(s_hour_calls == 0);
    /* With no card it asks all the same (the count is not kept) */
    fresh(); s_sd_ok = false; s_flash_pending = 7; s_hour_calls = 0; ota_hourly_step(2, true);
    CHECK(s_hour_calls == 1 && strstr(s_last_hour, "20261118,21,7"));

    /* 7.07: "Check for update now": the same slot, records waiting or not; not when the record did not go out */
    fresh(); s_command = "CMD 7 UPDATE"; s_commands = 1; s_hour_calls = 0; s_backlog = 2; ota_hourly_step(2, true);
    CHECK(s_hour_calls == 2 && strstr(s_last_hour, "&a=7&r=OK") && !strstr(s_last_hour, "&upd="));
    CHECK(!step(DAILY + 1)); CHECK(s_check_calls == 1); CHECK(!step(DAILY + 1)); CHECK(s_check_calls == 1);
    fresh(); s_hour_calls = 0; ota_hourly_step(2, false); CHECK(strstr(s_last_hour, "&a=7&r=OK&upd=NO")); CHECK(!step(DAILY + 1)); CHECK(s_check_calls == 0);
    /* An endless row of commands: 4 in a slot, then the next 4 slots ask, then once an hour again */
    fresh(); s_command = "CMD 9 STATUS"; s_commands = 99; s_hour_calls = 0; ota_hourly_step(2, true); CHECK(s_hour_calls == 5);
    s_commands = 0;
    for (int k = 3; k < 10; k++) { s_hour_calls = 0; set_clock(1, 10); ota_hourly_step(k, true); CHECK(s_hour_calls == (k < 7)); }
    /* Close to the next slot no command is begun; nonsense, and one this firmware does not know */
    fresh(); s_commands = 1; s_hour_calls = 0; set_clock(12, 0); ota_hourly_step(2, true); CHECK(s_hour_calls == 1);
    static const char *const odd[] = { "CMD", "CMD ", "CMD x SET", "CMD 0 STATUS", "CMD 5", "OTA NONE", "<html>CMD 4 STOP" };
    for (unsigned i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) { fresh(); s_command = odd[i]; s_commands = 1; s_hour_calls = s_runs = 0; ota_hourly_step(2, true); CHECK(s_hour_calls == 1 && s_runs == 0); }
    fresh(); s_command = "CMD 5 FLY"; s_hour_calls = 0; ota_hourly_step(2, true); CHECK(strstr(s_last_hour, "&a=5&r=UNKNOWN"));
    static const char *const unsign[] = { "CMD 6 SET", "CMD 6 SET ", "CMD 6 SET 12 STOP", "CMD 6 SET 12 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef STOP" };
    for (unsigned i = 0; i < 4; i++) { fresh(); s_command = unsign[i]; s_hour_calls = s_runs = 0; ota_hourly_step(2, true); CHECK(s_runs == 0 && strstr(s_last_hour, i ? "&a=6&r=BADSIG&gb=" : "&a=6&r=UNKNOWN")); }

    printf("%s: ota_test, %d checks, %d failed\n", s_fails ? "FAILED" : "ALL PASS", s_checks_run, s_fails);
    return s_fails ? 1 : 0;
}
