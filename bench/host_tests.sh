#!/bin/bash
R=$(cd "$(dirname "$0")/.." && pwd); O=${OUT:-/tmp/aio_bench}/precommit2; mkdir -p $O
cd $R/LPC1768/boot/test
F="-std=gnu11 -g -O1 -fsanitize=address,undefined -I.. -I../.."
cc $F -o $O/bt1768 boot_test.c ../boot_core.c ../fw_journal.c && $O/bt1768 | tail -1
cc $F -DFW_TARGET_LPC845 -o $O/bt845 boot_test.c ../boot_core.c ../fw_journal.c && $O/bt845 | tail -1
cc $F -DFW_TARGET_LPC845 -I../../../LPC845/boot -o $O/ctrl ctrl_test.c ../../fw_update.c ../../fw_ctrl.c ../../../LPC845/boot/fw845_recv.c ../boot_core.c ../fw_journal.c && $O/ctrl ../../../LPC845/ctrl.hex | tail -1
cc $F -o $O/csb ctrl_slot_b_test.c ../../fw_update.c ../fw_journal.c && $O/csb ../../../LPC845/ctrl.hex | tail -1
cc $F -o $O/ut update_test.c ../../fw_update.c ../boot_core.c ../fw_journal.c
$O/ut $R/LPC1768/Debug/fw_bihar.hex 1 | tail -1
# The KSNDMC builds live outside the repo: name them with KSN_TRG_HEX / KSN_TWS_HEX
for pair in "${KSN_TRG_HEX:-}:0:KSNDMC_TRG" "${KSN_TWS_HEX:-}:2:KSNDMC_TWS"; do
    hex=${pair%%:*}; rest=${pair#*:}; type=${rest%%:*}; name=${rest#*:}
    if [ -n "$hex" ] && [ -f "$hex" ]; then
        $O/ut "$hex" "$type" | tail -1
    else
        echo "SKIPPED $name update test: set ${name/KSNDMC_/KSN_}_HEX to its fw_*.hex"
    fi
done
cc $F -DFW_TARGET_LPC845 -I$R/LPC1768 -I$R/LPC1768/boot -o $O/cit $R/LPC1768/tests/ctrl_isp_test.c $R/LPC1768/ctrl_isp_core.c $R/LPC1768/fw_update.c $R/LPC1768/boot/boot_core.c $R/LPC1768/boot/fw_journal.c && $O/cit $R/LPC845/ctrl.hex $R/LPC845/LPC845_BOOT.bin $R/LPC845/LPC845_TWS.bin | tail -1
python3 $R/bench/frame_compat_test.py $R | tail -1
python3 $R/bench/rtc_check_test.py $R | tail -1
for t in 0 1 2; do cc $F -DUNIT_CFG=$t -I$R/LPC1768 -o $O/sid$t $R/LPC1768/tests/station_id_test.c $R/LPC1768/telemetry_formatter.c && $O/sid$t | tail -1; done
cc $F -I$R/LPC1768 -o $O/npt $R/LPC1768/tests/net_policy_test.c $R/LPC1768/net_policy.c && $O/npt | tail -1
cc $F -I$R/LPC1768 -o $O/smst $R/LPC1768/tests/sms_cmd_test.c $R/LPC1768/sms_cmd.c && $O/smst | tail -1
# 7.07: signing, against Python's
KEY=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef; KEYDEF="-DSEC_OFFICE_CMD=\"$KEY\""
cc $F "$KEYDEF" -I$R/LPC1768 -o $O/ost $R/LPC1768/tests/office_sign_test.c $R/LPC1768/office_sign.c && python3 - $O/ost $KEY <<'EOS'
import hmac, subprocess, sys
lines = ["x" * n for n in range(0, 300)] + ["AIO9Q1|001922|20261219091702a7"]
got = subprocess.run([sys.argv[1]], input="\n".join(lines) + "\n", capture_output=True, text=True).stdout.split()
bad = len(got) != len(lines) or any(g != hmac.new(sys.argv[2].encode(), l.encode(), "sha256").hexdigest() for g, l in zip(got, lines))
print(f"{'FAILED' if bad else 'ALL PASS'}: office_sign_test, {len(lines)} texts")
EOS
# Firmware over the air: the download logic (pretend server, card and clock), and the modem reply
# parser taken as it stands from the driver
{ sed -n '/^static int office_count/,/^}/p;/^static bool change_run/,/^}/p;/^bool sim7600_office_change/,/^}/p' $R/LPC1768/sim7600_driver.c; } > $O/change_run.inc
cc $F -DOTA_STOP_BEFORE_SLOT_S_FOR_TEST=330 -I$O -I$R/LPC1768/tests/host_stubs -I$R/LPC1768 -o $O/otat $R/LPC1768/tests/ota_test.c $R/LPC1768/ota.c $R/LPC1768/text_scan.c $R/LPC1768/office_sign.c $R/LPC1768/sms_cmd.c "$KEYDEF" && HOUR_PATH=$O/hour.txt $O/otat | tail -1
sed -n '/^static size_t __attribute__((noinline)) get_collect/,/^const char \*sim7600_http_get/p' $R/LPC1768/sim7600_driver.c | sed '$d' > $O/get_collect.inc
cc $F -I$O -o $O/otag $R/LPC1768/tests/ota_get_test.c && $O/otag | tail -1
sed -n '/^#define GET_DROPPED_MS/,/^}/p' $R/LPC1768/sim7600_driver.c > $O/http_get.inc
cc $F -I$O -o $O/hget $R/LPC1768/tests/http_get_test.c && $O/hget | tail -1
# 7.07: the hourly question as the unit wrote it, to the real office page: taken and shown
bash $R/bench/hourly_test.sh $O $KEY
# 7.07: the office's commands and a change of the signing key, on the real office page (another test key is the old one)
OLDKEY=$(printf '5%.0s' $(seq 64))
cc $F -DUNIT_CFG=1 -DOTA_STOP_BEFORE_SLOT_S_FOR_TEST=330 -I$O -I$R/LPC1768/tests/host_stubs -I$R/LPC1768 -o $O/otold $R/LPC1768/tests/ota_test.c $R/LPC1768/ota.c $R/LPC1768/text_scan.c $R/LPC1768/office_sign.c $R/LPC1768/sms_cmd.c "-DSEC_OFFICE_CMD=\"$OLDKEY\""
cc $F -DUNIT_CFG=1 -DOTA_STOP_BEFORE_SLOT_S_FOR_TEST=330 -I$O -I$R/LPC1768/tests/host_stubs -I$R/LPC1768 -o $O/otnew $R/LPC1768/tests/ota_test.c $R/LPC1768/ota.c $R/LPC1768/text_scan.c $R/LPC1768/office_sign.c $R/LPC1768/sms_cmd.c "$KEYDEF"
python3 $R/bench/office_cmd_test.py $O $O/otnew $O/otold $KEY $OLDKEY
# Health report (v6.9.60): built from a pretend SLOTS.CSV
cc $F -I$R/LPC1768/tests/host_stubs -I$R/LPC1768 -o $O/hlt $R/LPC1768/tests/health_test.c $R/LPC1768/health.c $R/LPC1768/text_scan.c && $O/hlt | tail -1
# 7.02: the SD backlog slot after slot against a pretend server, from the firmware's own code
# (storage_log.c's backlog section, main.c post_backlog_record and the slot's backlog loop)
sed -n '/Backlog Records Management on SD Card/,/^\/\* Firmware files/p' $R/LPC1768/storage_log.c | sed '1,2d;$d' > $O/bk_store.inc
sed -n '/^static bool post_backlog_record/,/^}/p' $R/LPC1768/main.c > $O/bk_post.inc
grep -E '^#define (SET_ASIDE_RETRIES|SET_ASIDE_RETRY_SLOT|NO_ANSWER_STRIKES)' $R/LPC1768/main.c > $O/bk_defs.inc
sed -n '/^            uint8_t backlogs_sent = 0;/,/^            storage_backlog_cleanup_if_all_sent();/p' $R/LPC1768/main.c > $O/bk_loop.inc
cc $F -Wno-unused-function -I$O -o $O/bkt $R/LPC1768/tests/backlog_test.c && $O/bkt | tail -1
# CTRL v1.18: the rain debounce (LPC845 main.c debounce_rfpin) against rain gauge waveforms
sed -n '/^#define RF_HOLDOFF_CALLS/,/^void Pin_init/p' $R/LPC845/main.c | sed '$d' > $O/rf_debounce.inc
cc $F -I$O -o $O/rdt $R/LPC845/tests/rain_debounce_test.c && $O/rdt | tail -1
# 7.02: MENU > SET DATE/TIME keeps the rain total in the same rain day (ui_display.c time_set_keeps_rain)
{ grep '^#define RAIN_CLOSE_SLOT' $R/LPC1768/intermcu_protocol.c
  for fn in "static bool ts14_valid" "static int digits2" "bool intermcu_rain_close_date" "bool intermcu_ts14_believable"; do
    sed -n "/^${fn}(/,/^}/p" $R/LPC1768/intermcu_protocol.c; done; } > $O/ts_funcs.inc
sed -n '/RAIN_KEEP_RULE_BEGIN/,/RAIN_KEEP_RULE_END/p' $R/LPC1768/ui_display.c > $O/keep_rule.inc
cc $F -Wno-unused-function -I$O -o $O/tsr $R/LPC1768/tests/time_set_rain_test.c && $O/tsr | tail -1
# 7.06: an SMS list longer than the modem receive buffer (a SIM full of adverts)
{ sed -n '/^static void rx_settle_and_snapshot/,/^}/p;/^static bool wait_response(.*size_t capture_size)$/,/^}/p' $R/LPC1768/sim7600_driver.c
  sed -n '/^static void sms_field/,/^}/p;/^static int .*read_inbox/,/^}/p;/^static bool list_sms/,/^}/p' $R/LPC1768/sim7600_driver.c; } > $O/sms_list.inc
cc $F -I$O -I$R/LPC1768 -o $O/slt $R/LPC1768/tests/sms_list_test.c $R/LPC1768/sms_cmd.c && $O/slt | tail -1
# 7.06: a stored sample asked for twice, and a web page that is not a delivery
sed -n '/RECORD_TWICE_BEGIN/,/RECORD_TWICE_END/p' $R/LPC1768/intermcu_protocol.c > $O/record_twice.inc
sed -n '/WEB_PAGE_BEGIN/,/WEB_PAGE_END/p' $R/LPC1768/sim7600_driver.c > $O/web_page.inc
cc $F -I$O -o $O/rtw $R/LPC1768/tests/record_twice_test.c && $O/rtw | tail -1
# 7.06: the rain total returned to a restarted CTRL, checked against what it then reports
sed -n '/RAIN_RETURN_BEGIN/,/RAIN_RETURN_END/p' $R/LPC1768/main.c > $O/rain_return.inc
cc $F -I$O -I$R/LPC1768 -o $O/rrt $R/LPC1768/tests/rain_return_test.c && $O/rrt | tail -1
# 7.07: the small sscanf against the C library's, with every format the sources use
cc $F -I$R/LPC1768 -o $O/tst $R/LPC1768/tests/text_scan_test.c $R/LPC1768/text_scan.c && $O/tst $(ls $R/LPC1768/*.c | grep -v text_scan) | tail -1
# 7.07: the packed log lines read the same as the plain ones
python3 $R/scripts/pack_log.py $R/LPC1768 $O/packed > /dev/null
sed -n '/^#ifdef LOG_PACKED/,/^static void format_log_time/p' $R/LPC1768/storage_log.c | sed '$d' > $O/log_line.inc
cc $F -I$O -I$O/packed -o $O/lpt $R/LPC1768/tests/log_pack_test.c && $O/lpt | tail -1
# 7.07: the clock put back over slots already recorded
sed -n '/POWER_RULE_BEGIN/,/POWER_RULE_END/p' $R/LPC1768/main.c > $O/power_rule.inc
cc $F -I$O -I$R/LPC1768 -o $O/plt $R/LPC1768/tests/power_loss_test.c && $O/plt | tail -8
cc $F -I$R/LPC1768 -o $O/sat $R/LPC1768/tests/slot_again_test.c && $O/sat | tail -1
# 7.07: a record read back from the modem before it goes out, on a line that damages it
sed -n '/CHECKED_SEND_BEGIN/,/CHECKED_SEND_END/p' $R/LPC1768/sim7600_driver.c > $O/checked_send.inc
cc $F -I$O -o $O/cst $R/LPC1768/tests/checked_send_test.c && $O/cst | tail -1
# CTRL v1.19: the solar charger's line
sed -n '/^void USART1_IRQHandler/,/^}/p' $R/LPC845/main.c > $O/solar_rx.inc
cc $F -I$O -o $O/srt $R/LPC845/tests/solar_rx_test.c && $O/srt | tail -1
