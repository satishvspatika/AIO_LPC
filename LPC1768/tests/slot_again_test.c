/* 7.07: the clock put back over slots already recorded: no second record of one (main.c run_slot).
 * The firmware's own flash_log.c on a simulated flash; see bench/host_tests.sh. */
#define FLASH_LOG_HOST_TEST
#include <stdio.h>
#include "../flash_log.c"
bool flash_nvram_set_rain_reset_seq(uint32_t seq) { (void)seq; return true; }
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
/* run_slot's rule */
static bool made_again(int32_t id) { return flash_log_newest_slot() != id && flash_log_has_slot(id); }

int main(void)
{
    memset(g_flash_sim, 0xFF, sizeof(g_flash_sim));
    flash_log_init();
    CHECK(!made_again(1000));                       /* Empty log */
    for (int32_t s = 1000; s < 1010; s++) CHECK(flash_log_append(s, "r", "p") != 0);
    CHECK(!made_again(1010));                       /* The next slot */
    CHECK(!made_again(1009));                       /* The newest, run again after a restart: resent as stored */
    CHECK(made_again(1008)); CHECK(made_again(1000));   /* Clock put back 1 and 9 slots */
    CHECK(!made_again(999));                        /* Back to a slot never recorded: made */
    CHECK(flash_log_append(1012, "r", "p") != 0);
    CHECK(!made_again(1011));                       /* A missed slot between two others is still filled */
    flash_log_note_delivery(flash_log_newest_seq(), false);
    CHECK(!flash_log_has_slot((int32_t)flash_log_newest_seq()));    /* An outage mark is not a record */
    flash_log_init();
    CHECK(made_again(1005));                        /* After a power-off too */
    /* No card, an install restarts the unit at the slot's end: marked sent, it is not sent again (001961, 19 Dec 2026) */
    CHECK(flash_log_append(1013, "r", "p") != 0);
    const uint32_t seq = flash_log_newest_seq();
    CHECK(!flash_log_slot_marked_sent(1013));       /* Cut off mid-send, or not delivered: the re-run sends it */
    CHECK(flash_log_mark_sent(seq));
    CHECK(flash_log_slot_marked_sent(1013)); CHECK(!flash_log_slot_marked_sent(1014)); CHECK(!flash_log_slot_marked_sent(1012));
    flash_log_init();
    CHECK(flash_log_slot_marked_sent(1013)); CHECK(flash_log_pending_count() == 0);
    CHECK(flash_log_append(1014, "r", "p") != 0);
    CHECK(!flash_log_slot_marked_sent(1014)); CHECK(!flash_log_slot_marked_sent(1013));
    for (int32_t s = 2000; s < 2000 + 700; s++) CHECK(flash_log_append(s, "r", "p") != 0);
    CHECK(!made_again(1005));                       /* Overwritten by now */
    flash_log_erase_all();
    CHECK(!made_again(2650));                       /* ERASE DATA */
    /* A mark asked for a record erased just before (its number is used again later): not written */
    CHECK(flash_log_mark_sent(5)); CHECK(flash_log_newest_seq() == 0);
    for (int32_t s = 3000; s < 3005; s++) CHECK(flash_log_append(s, "r", "p") != 0);
    CHECK(flash_log_newest_seq() == 5); CHECK(!flash_log_slot_marked_sent(3004));
    CHECK(flash_log_mark_pending(5)); CHECK(flash_log_pending_count() == 1);
    printf("%s: slot_again_test, %d checks\n", fails ? "FAILED" : "ALL PASS", checks);
    return fails != 0;
}
