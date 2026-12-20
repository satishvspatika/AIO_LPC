/* 7.07, low battery: the power lost again and again with the modem (main.c, the rule; flash_log.c, the count).
 * The rule is taken from main.c by bench/host_tests.sh. */
#define FLASH_LOG_HOST_TEST
#include <stdio.h>
#include "../flash_log.c"
#define POWER_LOSSES_SAVING 3
#include "power_rule.inc"
bool flash_nvram_set_rain_reset_seq(uint32_t seq) { (void)seq; return true; }
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

/* A unit: the battery holds without the modem; with it only while `strong`. One call is one start of the board. */
static int32_t next_slot = 1000;
static int modem_on, dropped, stored, sent;
static void start(char wake, int ctrl_reset, uint32_t own, bool strong, int32_t slot)
{
    flash_log_init();
    const bool lost = power_was_lost(wake, ctrl_reset, own);
    if (lost) flash_log_note_power(false);
    int losses = flash_log_power_losses();
    const bool saving = power_saving(losses, wake, lost, (int)(slot % 96));
    if (losses > 0 && !flash_log_has_slot(slot)) { flash_log_append(slot, "r", "p"); stored++; }
    if (saving) return;
    modem_on++;
    if (!strong) { dropped++; return; }
    if (!flash_log_has_slot(slot)) { flash_log_append(slot, "r", "p"); stored++; }
    sent++;
    if (losses > 0) CHECK(flash_log_note_power(true));
}
/* One slot: woken by the CTRL; each time the power drops out, the unit starts again in the same slot */
static void run_slot(bool strong)
{
    int before = dropped;
    start('S', 1, 1, strong, next_slot);
    for (int again = 0; dropped != before; again++) {
        CHECK(again < 4);                       /* It ends by itself */
        if (again >= 4) break;
        before = dropped;
        start('B', again & 1 ? 8 : 1, 1, strong, next_slot);
    }
    next_slot++;
}

int main(void)
{
    /* What counts as a loss */
    CHECK(power_was_lost('B', 1, 0x01)); CHECK(power_was_lost('B', 8, 0x09)); CHECK(power_was_lost('B', 9, 0x01));
    CHECK(power_was_lost('S', 1, 0x08)); CHECK(power_was_lost('?', -1, 0x08));
    CHECK(!power_was_lost('S', 1, 0x01));       /* Every normal slot: the CTRL switched the board on */
    CHECK(!power_was_lost('K', 1, 0x01)); CHECK(!power_was_lost('?', -1, 0x01));
    CHECK(!power_was_lost('B', 16, 0x01));      /* CTRL update */
    CHECK(!power_was_lost('B', 4, 0x01));       /* CTRL watchdog */
    CHECK(!power_was_lost('B', 2, 0x01));       /* Reset pin: MCU-Link or the ROM loader */
    CHECK(!power_was_lost('B', 1, 0x00)); CHECK(!power_was_lost('B', 1, 0x04));  /* This board alone restarted */
    CHECK(!power_was_lost('B', 0, 0x01));

    memset(g_flash_sim, 0xFF, sizeof(g_flash_sim));
    flash_log_init();
    for (int i = 0; i < 8; i++) run_slot(true);
    CHECK(sent == 8); CHECK(dropped == 0); CHECK(flash_log_newest_seq() == 8);  /* Good power: not one extra page */

    /* A battery changed, or two short interruptions: nothing is held back */
    start('B', 1, 1, true, next_slot++); CHECK(sent == 9); CHECK(flash_log_power_losses() == 0);
    start('B', 1, 1, false, next_slot); start('B', 1, 1, true, next_slot++); CHECK(sent == 10);
    CHECK(flash_log_power_losses() == 0);

    /* A flat battery for a day: 3 drop-outs, then one an hour; every record is kept */
    dropped = modem_on = 0; const int had = stored;
    for (int i = 0; i < 96; i++) run_slot(false);
    CHECK(stored - had == 96); CHECK(dropped >= 3); CHECK(dropped <= 3 + 24); CHECK(sent == 10);
    CHECK(flash_log_power_losses() >= 3);

    /* Charged again: normal within the hour, whatever the slot, and it stays so */
    const int32_t from = next_slot; const int s0 = sent;
    while (sent == s0 && next_slot < from + 10) run_slot(true);
    CHECK(next_slot - from <= 4); CHECK(flash_log_power_losses() == 0);
    for (int i = 0; i < 20; i++) run_slot(true);
    CHECK(sent == s0 + 21);

    /* Someone at the unit (DSP key) gets the modem at once */
    for (int i = 0; i < 5; i++) flash_log_note_power(false);
    CHECK(flash_log_power_losses() == 5);
    CHECK(power_saving(5, 'S', false, 1)); CHECK(!power_saving(5, 'S', false, 4)); CHECK(!power_saving(5, 'K', false, 1));
    CHECK(power_saving(5, 'B', true, 4));       /* Not again in the slot that has just dropped out */
    CHECK(!power_saving(2, 'S', false, 1)); CHECK(!power_saving(2, 'B', true, 1));

    /* Going up and down for two weeks (the log wraps twice): never stuck, never a run of drop-outs */
    for (int i = 0; i < 96 * 14; i++) {
        dropped = 0;
        run_slot((i / 37) % 2 == 0);
        CHECK(dropped <= 3);
    }
    for (int i = 0; i < 5; i++) run_slot(true);
    CHECK(flash_log_power_losses() == 0);
    flash_log_note_power(false); flash_log_erase_all(); CHECK(flash_log_power_losses() == 0);
    printf("%s: power_loss_test, %d checks\n", fails ? "FAILED" : "ALL PASS", checks);
    return fails != 0;
}
