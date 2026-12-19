/* 7.07: ctrl.hex kept as text in the main board's staging slot (OTA with no card): checked and handed over
 * exactly as from the card, and refused when cut short or altered. Argument: ctrl.hex */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../fw_update.h"
#include "../fw_layout.h"

static uint8_t s_flash[0x80000], s_card[0x20000], s_out[2][0x8000];
static uint32_t s_len, s_pos, s_got[2];
static int s_to;
const uint8_t *fw_hal_ptr(uint32_t addr) { assert(addr < sizeof(s_flash)); return &s_flash[addr]; }
bool fw_hal_erase(uint32_t sector) { (void)sector; assert(0); return false; }
bool fw_hal_program(uint32_t addr, const void *src, uint32_t len) { (void)addr; (void)src; (void)len; assert(0); return false; }
bool fw_file_open(const char *name, uint32_t *size) { assert(name); s_pos = 0; *size = s_len; return true; }
int fw_file_read(void *buf, uint32_t len) { uint32_t n = s_len - s_pos < len ? s_len - s_pos : len; memcpy(buf, s_card + s_pos, n); s_pos += n; return (int)n; }
void fw_file_close(void) {}
static bool sink(uint32_t off, const uint8_t *d, uint32_t n) { assert(off == s_got[s_to]); memcpy(&s_out[s_to][off], d, n); s_got[s_to] += n; return true; }
static void put(uint32_t n) { memset(s_flash, 0xFF, sizeof(s_flash)); memcpy(&s_flash[FW_SLOT_B_BASE], s_card, n); }

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb"); assert(f);
    s_len = (uint32_t)fread(s_card, 1, sizeof(s_card), f); fclose(f);
    assert(s_len > 20000 && s_len < FW_SLOT_SIZE);
    fw_file_info_t a, b;
    put(s_len);
    assert(fw_ctrl_check("ctrl.hex", &a, NULL) == FW_OK && fw_ctrl_check(FW_FILE_IN_SLOT_B, &b, NULL) == FW_OK);
    assert(a.crc32 == b.crc32 && a.length == b.length && strcmp(a.version, b.version) == 0);
    s_to = 0; assert(fw_ctrl_stream("ctrl.hex", &a, sink, 48, NULL) == FW_OK);
    s_to = 1; assert(fw_ctrl_stream(FW_FILE_IN_SLOT_B, &b, sink, 48, NULL) == FW_OK);
    assert(s_got[0] == a.length && s_got[1] == a.length && memcmp(s_out[0], s_out[1], a.length) == 0);
    int cut = 0, bad = 0;
    for (uint32_t n = 0; n < s_len - 13; n += 997) { put(n); assert(fw_ctrl_check(FW_FILE_IN_SLOT_B, &b, NULL) != FW_OK); cut++; }
    for (uint32_t i = 1; i < s_len; i += 499) {
        if (s_card[i] <= ' ' || s_card[i] == ':') continue;
        put(s_len); s_flash[FW_SLOT_B_BASE + i] = s_card[i] == '0' ? '1' : '0';
        assert(fw_ctrl_check(FW_FILE_IN_SLOT_B, &b, NULL) != FW_OK); bad++;
    }
    for (uint32_t i = 0; i < FW_SLOT_SIZE; i++) s_flash[FW_SLOT_B_BASE + i] = ':';   /* Full to the slot's end */
    assert(fw_ctrl_check(FW_FILE_IN_SLOT_B, &b, NULL) != FW_OK);
    printf("ALL PASS: ctrl_slot_b_test, %s from staging as from the card, %d cut and %d altered refused\n", a.version, cut, bad);
    return 0;
}
