#include "flash_nvram.h"
#include "flash_log.h"
#include "user_config.h"
#include "LPC17xx.h"
#include <string.h>
#include <stddef.h>
#include "FreeRTOS.h"
#include "task.h"
#ifdef TEST_FAULTS
#include "hal_power.h"
/* Bench test build only (KEY TEST, LEFT): cut power with the settings sector erased, not rewritten */
volatile int g_test_cut_after_erase = 0;
#endif

#define IAP_LOCATION    0x1FFF1FF1

typedef void (*IAP_ENTRY)(unsigned long[], unsigned long[]);
static const IAP_ENTRY iap_call = (IAP_ENTRY)IAP_LOCATION;

static unsigned long s_iap_cmd[5];
static unsigned long s_iap_res[5];

static char s_active_station_id[16] = STATION_ID_DEFAULT;
static char s_active_last_logged[20] = "NO DATA YET";

/* Robust In-Application Programming (IAP) writer for Sector 1 (0x1000)
 * Uses clock fallback (100MHz CCLK -> 398MHz PLL timing used by legacy TWS firmware)
 * and read-back hardware verification with memcmp. */
/* From main RAM: a caller's stack (in AHB SRAM) can be a source the boot ROM refuses (fw_app.c).
 * Two pages: 0x1000 settings, 0x1100 remote settings (v6.9.41, set by SMS). The sector is erased as a
 * whole, so every write puts both back: the page not being changed is copied from flash first. */
static uint32_t s_sector_src[128];

static bool iap_write_sector1_pages(void);

/* Writers run in the UI, modem and main tasks (review, v6.9.51). With the scheduler suspended from
 * the copy of the other page to the end of the write, no task can copy the sector while it is
 * erased (it would write the blank page back: station ID, office numbers, STOP lost), share
 * s_sector_src, or read blank settings meanwhile. Interrupts still run; the waits are busy loops.
 * Before the scheduler starts this only counts up and down. */
/* Settings page (0x1000) */
static bool iap_write_sector1(const void *src_buf, size_t len)
{
    if (!src_buf || len != 256) return false;
    vTaskSuspendAll();
    memcpy(s_sector_src, src_buf, 256);
    memcpy((uint8_t *)s_sector_src + 256, (const void *)REMOTE_PAGE_ADDR, 256);
    bool ok = iap_write_sector1_pages();
    xTaskResumeAll();
    return ok;
}

/* Remote settings page (0x1100) */
static bool iap_write_remote_page(const void *src_buf)
{
    vTaskSuspendAll();
    memcpy(s_sector_src, (const void *)PARAM_SECTOR_ADDR, 256);
    memcpy((uint8_t *)s_sector_src + 256, src_buf, 256);
    bool ok = iap_write_sector1_pages();
    xTaskResumeAll();
    return ok;
}

/* Ends what a setter began with vTaskSuspendAll (the calls nest) */
static bool settings_save(const uint8_t *page)
{
    const bool ok = iap_write_sector1(page, 256);
    xTaskResumeAll();
    return ok;
}

static bool iap_write_sector1_pages(void)
{
    const void *src_buf = s_sector_src;
    const size_t len = 512;

    static const uint32_t clocks[] = { 100000, 398000, 12000 };

    for (size_t c = 0; c < sizeof(clocks) / sizeof(clocks[0]); c++) {
        uint32_t clk = clocks[c];

        /* Step 1: Prepare Sector 1 for Erase */
        s_iap_cmd[0] = 50;
        s_iap_cmd[1] = PARAM_SECTOR;
        s_iap_cmd[2] = PARAM_SECTOR;
        __disable_irq();
        iap_call(s_iap_cmd, s_iap_res);
        __enable_irq();
        if (s_iap_res[0] != 0) continue;

        /* Delay between prepare and erase */
        for (volatile int d = 0; d < 20000; d++);

        /* Step 2: Erase Sector 1 */
        s_iap_cmd[0] = 52;
        s_iap_cmd[1] = PARAM_SECTOR;
        s_iap_cmd[2] = PARAM_SECTOR;
        s_iap_cmd[3] = clk;
        __disable_irq();
        iap_call(s_iap_cmd, s_iap_res);
        __enable_irq();
        if (s_iap_res[0] != 0) continue;

        /* Critical: Settling delay after sector erase (~100-200ms) */
        for (volatile int d = 0; d < 300000; d++);
#ifdef TEST_FAULTS
        if (g_test_cut_after_erase) {
            hal_power_sleep_system(); /* $f7: the LPC845 cuts this chip's rail */
            for (;;) {
                vTaskDelay(100 / portTICK_RATE_MS); /* if $f7 is lost, the watchdog resets with the sector blank */
            }
        }
#endif

        /* Step 3: Prepare Sector 1 again before write */
        s_iap_cmd[0] = 50;
        s_iap_cmd[1] = PARAM_SECTOR;
        s_iap_cmd[2] = PARAM_SECTOR;
        __disable_irq();
        iap_call(s_iap_cmd, s_iap_res);
        __enable_irq();
        if (s_iap_res[0] != 0) continue;

        /* Delay between prepare and write */
        for (volatile int d = 0; d < 20000; d++);

        /* Step 4: Copy RAM to Flash (512 bytes: both pages) */
        s_iap_cmd[0] = 51;
        s_iap_cmd[1] = PARAM_SECTOR_ADDR;
        s_iap_cmd[2] = (unsigned long)src_buf;
        s_iap_cmd[3] = 512;
        s_iap_cmd[4] = clk;
        __disable_irq();
        iap_call(s_iap_cmd, s_iap_res);
        __enable_irq();

        /* Settling delay */
        for (volatile int d = 0; d < 50000; d++);

        /* Step 5: Read-back verification directly against physical Flash address */
        if (s_iap_res[0] == 0 && memcmp((const void *)PARAM_SECTOR_ADDR, src_buf, len) == 0) {
            return true;
        }
    }

    return false;
}

static nvram_init_state_t s_settings_state = NVRAM_OK;

nvram_init_state_t flash_nvram_init_state(void)
{
    return s_settings_state;
}

/* The ID as every payload format carries it: KSNDMC_TRG stn_id=, BIHAR_TRG "StnNo":", KSNDMC_TWS stn_no= */
static bool station_id_from_records(char out[STATION_ID_MAX + 1])
{
    static const char *const keys[] = { "stn_id=", "\"StnNo\":\"", "stn_no=" };
    const flash_log_page_t *rec = flash_log_newest_with_payload();   /* A stopped record has no payload */
    if (!rec) {
        return false;
    }
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
        const char *at = strstr(rec->payload, keys[k]);
        if (!at) {
            continue;
        }
        at += strlen(keys[k]);
        int n = 0;
        while (n < STATION_ID_MAX && at[n] >= '0' && at[n] <= '9') {
            out[n] = at[n];
            n++;
        }
        out[n] = '\0';
        return n >= 4;
    }
    return false;
}

void flash_nvram_init(void)
{
    const char *flash_str = (const char *)PARAM_SECTOR_ADDR;
    /* Legacy / Factory layout: offset 0 contains station ID string (e.g. "001061"), 4 to 8 digits
     * (8 for Bihar; the old units' field is 8 bytes, no NUL when full) */
    if (flash_str[0] >= '0' && flash_str[0] <= '9') {
        int len = 0;
        while (len < STATION_ID_MAX && flash_str[len] >= '0' && flash_str[len] <= '9') {
            len++;
        }
        if (len >= 4) {
            char temp_id[STATION_ID_MAX + 1] = "";
            strncpy(temp_id, flash_str, len);
            temp_id[len] = '\0';

            /* User-configured custom Station ID: preserve permanently across power cycles & flashes */
            strncpy(s_active_station_id, temp_id, sizeof(s_active_station_id) - 1);
            s_active_station_id[sizeof(s_active_station_id) - 1] = '\0';
        }
    } else {
        /* Blank: a new unit, or power lost between erasing and rewriting this sector (it has one copy
         * and no spare sector for a second). The newest stored record still carries the station ID,
         * so a unit in service keeps its own ID instead of sending as the build default. */
        char found[STATION_ID_MAX + 1];
        const char *id = STATION_ID_DEFAULT;
        if (station_id_from_records(found)) {
            id = found;
            s_settings_state = NVRAM_ID_RECOVERED;
        } else {
            s_settings_state = (flash_log_newest_record() != NULL) ? NVRAM_ID_LOST : NVRAM_NEW_UNIT;
        }
        strncpy(s_active_station_id, id, sizeof(s_active_station_id) - 1);
        s_active_station_id[sizeof(s_active_station_id) - 1] = '\0';
        flash_nvram_set_station_id(id);
    }

    /* Boot sets Last Logged from the record log. Sector 1 holds only a stale copy from older firmware. */
    strncpy(s_active_last_logged, "NO DATA YET", sizeof(s_active_last_logged) - 1);
}

const char *flash_nvram_get_station_id(void)
{
    return s_active_station_id;
}

const char *flash_nvram_get_last_logged(void)
{
    return s_active_last_logged;
}

/* LOC_CHECK_BEGIN */
/* A position counts only with the date saved beside it. This sector was first written by older
 * firmware with a different layout, so these bytes can hold old values that look like a position. */
static bool location_date_valid(const char *d)
{
    for (int i = 0; i < 10; i++) {
        bool ok = (i == 4 || i == 7) ? (d[i] == '-') : (d[i] >= '0' && d[i] <= '9');
        if (!ok) {
            return false;
        }
    }
    return d[0] == '2' && d[1] == '0' && d[10] == '\0';
}

static bool location_values_valid(int32_t lat, int32_t lon)
{
    return lat != 0 && lon != 0 && lat >= -90000000 && lat <= 90000000 && lon >= -180000000 && lon <= 180000000;
}
/* LOC_CHECK_END */

bool flash_nvram_get_location(int32_t *lat_udeg, int32_t *lon_udeg)
{
    const station_nvram_params_t *p = (const station_nvram_params_t *)PARAM_SECTOR_ADDR;
    int32_t lat, lon;
    memcpy(&lat, &p->gps_lat_udeg, sizeof(lat));
    memcpy(&lon, &p->gps_lon_udeg, sizeof(lon));
    if (!location_date_valid(p->gps_date) || !location_values_valid(lat, lon)) {
        return false;
    }
    if (lat_udeg) *lat_udeg = lat;
    if (lon_udeg) *lon_udeg = lon;
    return true;
}

/* The tag tells a real value from old bytes in this sector */
#define FW_PROFILE_TAG 0x54505200UL /* 'TPR' */

int flash_nvram_get_profile(void)
{
    const station_nvram_params_t *p = (const station_nvram_params_t *)PARAM_SECTOR_ADDR;
    uint32_t tag;
    memcpy(&tag, &p->profile_tag, sizeof(tag));
    return ((tag & 0xFFFFFF00UL) == FW_PROFILE_TAG) ? (int)(tag & 0xFFUL) : -1;
}

bool flash_nvram_set_profile(int profile)
{
    uint8_t sector_buf[256] __attribute__((aligned(4)));
    uint32_t tag = FW_PROFILE_TAG | ((uint32_t)profile & 0xFFUL);
    vTaskSuspendAll();  /* 7.07: to settings_save: another task's change in between would be lost */
    memcpy(sector_buf, (const void *)PARAM_SECTOR_ADDR, 256);
    memcpy(sector_buf + offsetof(station_nvram_params_t, profile_tag), &tag, sizeof(tag));
    return settings_save(sector_buf);
}

#define RAIN_RESET_TAG 0x52535452UL /* 'RTSR' */

uint32_t flash_nvram_get_rain_reset_seq(void)
{
    const station_nvram_params_t *p = (const station_nvram_params_t *)PARAM_SECTOR_ADDR;
    uint32_t tag, seq;
    memcpy(&tag, &p->rain_reset_tag, sizeof(tag));
    memcpy(&seq, &p->rain_reset_seq, sizeof(seq));
    return (tag == RAIN_RESET_TAG) ? seq : 0;
}

bool flash_nvram_set_rain_reset_seq(uint32_t seq)
{
    if (flash_nvram_get_rain_reset_seq() == seq) {
        return true;    /* Nothing to write: spares the sector */
    }
    static uint8_t sector_buf[256] __attribute__((aligned(4)));   /* Static: called from the UI task */
    uint32_t tag = RAIN_RESET_TAG;
    vTaskSuspendAll();  /* 7.07: to settings_save: another task's change in between would be lost */
    memcpy(sector_buf, (const void *)PARAM_SECTOR_ADDR, 256);
    memcpy(sector_buf + offsetof(station_nvram_params_t, rain_reset_tag), &tag, sizeof(tag));
    memcpy(sector_buf + offsetof(station_nvram_params_t, rain_reset_seq), &seq, sizeof(seq));
    return settings_save(sector_buf);
}

const char *flash_nvram_get_location_date(void)
{
    const char *stored = (const char *)(PARAM_SECTOR_ADDR + offsetof(station_nvram_params_t, gps_date));
    return location_date_valid(stored) ? stored : "";
}

bool flash_nvram_set_location(int32_t lat_udeg, int32_t lon_udeg, const char *date)
{
    /* On the stack: this runs rarely, and permanent RAM is short */
    uint8_t sector_buf[256] __attribute__((aligned(4)));
    vTaskSuspendAll();  /* 7.07: to settings_save: another task's change in between would be lost */
    memcpy(sector_buf, (const void *)PARAM_SECTOR_ADDR, 256);

    memcpy(sector_buf + offsetof(station_nvram_params_t, gps_lat_udeg), &lat_udeg, sizeof(lat_udeg));
    memcpy(sector_buf + offsetof(station_nvram_params_t, gps_lon_udeg), &lon_udeg, sizeof(lon_udeg));
    size_t offset = offsetof(station_nvram_params_t, gps_date);
    size_t size = sizeof(((station_nvram_params_t *)0)->gps_date);
    memset(sector_buf + offset, 0, size);
    if (date) {
        strncpy((char *)(sector_buf + offset), date, size - 1);
    }
    return settings_save(sector_buf);
}

const char *flash_nvram_get_calib_result(void)
{
    const char *stored = (const char *)(PARAM_SECTOR_ADDR + offsetof(station_nvram_params_t, calib_result));
    return (stored[0] >= '0' && stored[0] <= '9') ? stored : "";
}

bool flash_nvram_set_calib_result(const char *result)
{
    if (!result) return false;

    static uint8_t sector_buf[256] __attribute__((aligned(4)));
    vTaskSuspendAll();  /* 7.07: to settings_save: another task's change in between would be lost */
    memcpy(sector_buf, (const void *)PARAM_SECTOR_ADDR, 256);

    size_t offset = offsetof(station_nvram_params_t, calib_result);
    memset(sector_buf + offset, 0, sizeof(((station_nvram_params_t *)0)->calib_result));
    strncpy((char *)(sector_buf + offset), result, sizeof(((station_nvram_params_t *)0)->calib_result) - 1);

    return settings_save(sector_buf);
}

void flash_nvram_note_last_logged(const char *last_logged_str)
{
    if (!last_logged_str || strlen(last_logged_str) < 5) return;
    strncpy(s_active_last_logged, last_logged_str, sizeof(s_active_last_logged) - 1);
    s_active_last_logged[sizeof(s_active_last_logged) - 1] = '\0';
}

bool flash_nvram_set_last_logged(const char *last_logged_str)
{
    if (!last_logged_str || strlen(last_logged_str) < 5) return false;

    static uint8_t sector_buf[256] __attribute__((aligned(4)));
    vTaskSuspendAll();  /* 7.07: to settings_save: another task's change in between would be lost */
    memcpy(sector_buf, (const void *)PARAM_SECTOR_ADDR, 256);

    /* Update last_logged at offset */
    size_t offset = offsetof(station_nvram_params_t, last_logged);
    memset(sector_buf + offset, 0, sizeof(((station_nvram_params_t *)0)->last_logged));
    strncpy((char *)(sector_buf + offset), last_logged_str, sizeof(((station_nvram_params_t *)0)->last_logged) - 1);

    bool ok = settings_save(sector_buf);
    if (ok) {
        strncpy(s_active_last_logged, last_logged_str, sizeof(s_active_last_logged) - 1);
        s_active_last_logged[sizeof(s_active_last_logged) - 1] = '\0';
    }
    return ok;
}

bool flash_nvram_set_station_id(const char *new_id)
{
    if (!new_id || strlen(new_id) < 4 || strspn(new_id, "0") == strlen(new_id)) return false;    /* 7.07: nor all zeros */

    static uint8_t sector_buf[256] __attribute__((aligned(4)));
    /* Read existing 256 bytes from Sector 1 to preserve other station parameters */
    vTaskSuspendAll();  /* 7.07: to settings_save: another task's change in between would be lost */
    memcpy(sector_buf, (const void *)PARAM_SECTOR_ADDR, 256);

    /* Update station ID at offset 0: up to 8 digits and a NUL, in bytes 0-11 (nothing else there) */
    memset(sector_buf, 0, 12);
    size_t id_len = strlen(new_id);
    if (id_len > STATION_ID_MAX) id_len = STATION_ID_MAX;
    strncpy((char *)sector_buf, new_id, id_len);
    sector_buf[id_len] = '\0';

    bool ok = settings_save(sector_buf);
    if (ok) {
        /* Update active RAM cache ONLY when flash write was verified 100% in silicon */
        strncpy(s_active_station_id, (char *)sector_buf, sizeof(s_active_station_id) - 1);
        s_active_station_id[sizeof(s_active_station_id) - 1] = '\0';
    }
    return ok;
}

bool flash_nvram_read(station_nvram_params_t *out_params)
{
    if (!out_params) return false;
    const station_nvram_params_t *flash_ptr = (const station_nvram_params_t *)PARAM_SECTOR_ADDR;

    if (flash_ptr->magic == PARAM_MAGIC) {
        memcpy(out_params, flash_ptr, sizeof(station_nvram_params_t));
        return true;
    }

    /* Sector 1 is blank / invalid: populate default factory parameters */
    memset(out_params, 0, sizeof(station_nvram_params_t));
    out_params->magic = PARAM_MAGIC;
    strncpy(out_params->stn_id, STATION_ID_DEFAULT, sizeof(out_params->stn_id) - 1);
    out_params->system_type = (UNIT_CFG == KSNDMC_TWS) ? 1 : 0;
    out_params->unit_cfg = UNIT_CFG;
    out_params->rf_resolution = RF_BUCKET_RESOLUTION;
    out_params->sd_debug_dump = SD_DEBUG_LOG_DEFAULT;
    return false;
}

bool flash_nvram_write(const station_nvram_params_t *in_params)
{
    if (!in_params) return false;

    /* Prepare buffer aligned to 256 bytes */
    station_nvram_params_t ram_copy;
    memcpy(&ram_copy, in_params, sizeof(station_nvram_params_t));
    ram_copy.magic = PARAM_MAGIC;

    return iap_write_sector1(&ram_copy, sizeof(ram_copy));
}

/* ---- Remote settings (v6.9.41): page 0x1100, set by SMS from office numbers ---- */
static uint32_t remote_crc(const remote_settings_t *r)
{
    const uint8_t *b = (const uint8_t *)r;
    uint32_t c = 0xFFFFFFFFUL;
    for (size_t i = 0; i < offsetof(remote_settings_t, crc); i++) {
        c ^= b[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xEDB88320UL & (0UL - (c & 1UL)));
        }
    }
    return ~c;
}

/* The page as stored, or the defaults (no server 2, mode 0, the firmware's office numbers) when it is
 * blank or damaged */
void flash_nvram_get_remote(remote_settings_t *out)
{
    const remote_settings_t *r = (const remote_settings_t *)REMOTE_PAGE_ADDR;
    if (r->magic == REMOTE_MAGIC && r->crc == remote_crc(r)) {
        memcpy(out, r, sizeof(*out));
        return;
    }
    memset(out, 0, sizeof(*out));
    out->magic = REMOTE_MAGIC;
    out->server_mode = 0;
    static const char *const defaults[] = { SMS_OFFICE_NUMBERS };
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]) && i < REMOTE_MAX_NUMBERS; i++) {
        strncpy(out->numbers[i], defaults[i], sizeof(out->numbers[i]) - 1);
    }
}

bool flash_nvram_set_remote(const remote_settings_t *in)
{
    static remote_settings_t page __attribute__((aligned(4)));
    vTaskSuspendAll();  /* 7.07: page is shared (the modem task by SMS, the main task for the office) */
    memcpy(&page, in, sizeof(page));
    page.magic = REMOTE_MAGIC;
    page.crc = remote_crc(&page);
    const bool ok = iap_write_remote_page(&page);
    xTaskResumeAll();
    return ok;
}

bool flash_nvram_erase_noted(uint32_t n, uint32_t at)
{
    const remote_settings_t *r = (const remote_settings_t *)REMOTE_PAGE_ADDR;
    return r->magic == REMOTE_MAGIC && r->crc == remote_crc(r) && r->erase_n == n && r->erase_at == at;
}

static remote_settings_t s_note;    /* Used with the scheduler suspended: no other change between the read and the write */

static bool note_save(void)
{
    const bool ok = flash_nvram_set_remote(&s_note);
    xTaskResumeAll();
    return ok;
}

bool flash_nvram_note_erase(uint32_t n, uint32_t at)
{
    vTaskSuspendAll();
    flash_nvram_get_remote(&s_note);
    s_note.erase_n = n;
    s_note.erase_at = at;
    return note_save();
}

bool flash_nvram_get_use_2g(uint32_t sim)
{
    const remote_settings_t *r = (const remote_settings_t *)REMOTE_PAGE_ADDR;
    return r->magic == REMOTE_MAGIC && r->crc == remote_crc(r) && r->use_2g == 1 && r->use_2g_sim == sim;
}

bool flash_nvram_set_use_2g(bool on, uint32_t sim)
{
    if (flash_nvram_get_use_2g(sim) == on) {
        return true;    /* Spares the sector */
    }
    vTaskSuspendAll();
    flash_nvram_get_remote(&s_note);
    s_note.use_2g = on ? 1 : 0;
    s_note.use_2g_sim = sim;
    return note_save();
}
