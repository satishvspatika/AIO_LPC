#!/bin/bash
# LPC (LPC1768 + LPC845): every check that needs no unit.   test_all.sh [quick|full]     Last line: PASS or FAIL.
#   quick  3 builds, host tests, code scan, keys      full  CTRL build, static analyser and worst-case stacks too
# Nothing in the project is changed: copies are built in $AIO_LPC_TEST (default ~/.cache/aio_lpc_test, keyed images: never commit).
MODE=${1:-full}; HERE=$(cd "$(dirname "$0")" && pwd -P); SK=$(dirname "$HERE"); P=$(cd "$SK/../../.." && pwd)
case $MODE in quick|full) ;; *) cat "$SK/references/help.txt"; exit 0;; esac
O=${AIO_LPC_TEST:-$HOME/.cache/aio_lpc_test}; mkdir -p "$O/log"; chmod 700 "$O"; mkdir "$O/running" 2>/dev/null || { echo "another run is going (or was cut off: remove $O/running)"; exit 2; }
trap 'rmdir "$O/running"' EXIT; trap 'kill $(jobs -p) 2>/dev/null; exit 130' INT TERM
rm -f "$O"/log/*; T0=$(date +%s); GCC=$P/tools/arm-toolchain/bin/arm-none-eabi
S=${OFFICE_SECRETS:-$P/../AIO9_5.0/secrets.h}; [ -f "$S" ] && export OFFICE_SECRETS=$S || echo "NOTE no secrets.h: built without the office key" > "$O/log/res_2_key"
NAME=(KSNDMC_TRG BIHAR_TRG KSNDMC_TWS); HEX=(fw_ksn_trg fw_bihar fw_ksn_tws); export P O GCC MODE SK
git -C "$P" status --porcelain | cksum > "$O/before"
res() { echo "$2" > "$O/log/res_$1"; }
step() { local n=$1; shift; "$@" > "$O/log/$n.txt" 2>&1; local r=$?; res 0_$n "$([ $r = 0 ] && echo OK || echo FAIL) $n: $(tail -1 "$O/log/$n.txt" | cut -c1-200)"; }
one() { local c=$1 d=$O/b$1; mkdir -p "$d"; [ -e "$d/tools" ] || ln -s "$(cd "$P/tools" && pwd -P)" "$d/tools"
  rsync -a --exclude /tools --exclude .git --exclude .claude --exclude '*.o' --exclude /bench --exclude /docs --exclude /ota_server --exclude /RELEASE --exclude /TEST_JIG "$P/" "$d/"
  sed -i '' "s/^#define UNIT_CFG .*/#define UNIT_CFG $c/" "$d/LPC1768/user_config.h"; bash "$d/LPC1768/build.sh" > "$O/log/build$c.txt" 2>&1; local r=$?
  local z e w; z=$(stat -f %z "$d/LPC1768/Debug/LPC1768_AIO.bin"); e=$("$GCC-nm" "$d/LPC1768/Debug/LPC1768_AIO.axf" | awk '$3=="_ebss"{print $1}'); w=$(grep warning "$O/log/build$c.txt" | grep -cvE 'not implemented|serial compilation|LTRANS|lto-wrapper')
  local ram=$((0x10008000-0x$e)) s=OK; [ $r = 0 ] && [ "$z" -le 131072 ] && [ $ram -ge 1500 ] || s=FAIL; [ $((131072-z)) -lt 512 ] && s=FAIL
  res 1_build$c "$(printf '%s build %-11s %s of 131072 bytes (%s free), main RAM %s free, warnings %s' $s "${NAME[$c]}" "$z" $((131072-z)) $ram "$w")"
  [ "$MODE" = full ] || return
  OUT=$O/st$c AXF=$d/LPC1768/Debug/LPC1768_AIO.axf bash "$P/bench/stack_static.sh" $c > "$O/log/stack$c.txt" 2>&1
  res 3_stack$c "$(awk -v n="${NAME[$c]}" '/^v.*_Task/{k++; if(m==""||$4<m){m=$4;t=$1}} END{print ((k>=9&&m>=256)?"OK":"FAIL"),"stack",n": least spare",m,"bytes in",t,"("k,"tasks)"}' "$O/log/stack$c.txt")"; }
ctrl() { local d=$O/ctrl; mkdir -p "$d"; [ -e "$d/tools" ] || ln -s "$(cd "$P/tools" && pwd -P)" "$d/tools"
  rsync -a --exclude /tools --exclude .git --exclude .claude --exclude /bench --exclude /docs --exclude /ota_server --exclude /RELEASE --exclude /TEST_JIG "$P/" "$d/"
  bash "$d/LPC845/build.sh" > "$O/log/ctrl.txt" 2>&1; local r=$? s=OK; [ $r = 0 ] || s=FAIL
  cmp -s "$d/LPC845/ctrl.hex" "$P/LPC845/ctrl.hex" && res 1_ctrl "$s build CTRL, the same as the project's ctrl.hex" || res 1_ctrl "$([ $s = OK ] && echo NOTE || echo FAIL) build CTRL: differs from the project's ctrl.hex (source changed since it was made?)"; }
an() { # <1768|845> <file>: gcc's static analyser on one file
  local I; if [ "$1" = 1768 ]; then cd "$O/b0/LPC1768" && "$GCC-gcc" -c -mcpu=cortex-m3 -mthumb -Os -fcommon -fanalyzer -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers -fno-diagnostics-show-caret -fdiagnostics-path-format=none -fno-delete-null-pointer-checks -D__USE_CMSIS=CMSISv1p30_LPC17xx -I. -Iboot -I"$P/CMSISv1p30_LPC17xx/inc" -I"$P/FreeRTOS_Library/include" -I"$P/FreeRTOS_Library/portable" -I"$P/FreeRTOS_Library/demo_code" -INXP/Drivers/include -Ifat_sd -IUSBHostLite -IDebug "$2" -o /dev/null
  else cd "$P/LPC845" && I=$(find . -name '*.h' -exec dirname {} \; | sort -u | sed 's/^/-I/' | tr '\n' ' ') && "$GCC-gcc" -c -mcpu=cortex-m0plus -mthumb -Os -fanalyzer -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers -fno-diagnostics-show-caret -fdiagnostics-path-format=none -DCPU_LPC845M301JBD64 -DFW_TARGET_LPC845 -I../LPC1768/boot -I../LPC1768 $I "$2" -o /dev/null; fi > "$O/log/an_$1_$(basename "$2").txt" 2>&1 || echo "NOT COMPILED" >> "$O/log/an_$1_$(basename "$2").txt"; }
export -f an
one 0 & b0=$!; one 1 & b1=$!; one 2 & b2=$!
step scan python3 "$HERE/robust_scan.py" "$SK" "$P" &
[ -f "$S" ] && step keys python3 "$HERE/secrets_check.py" "$S" "$P" &
[ "$MODE" = full ] && ctrl &
wait $b0 $b1 $b2
( OUT=$O/ht KSN_TRG_HEX=$O/b0/LPC1768/Debug/fw_ksn_trg.hex KSN_TWS_HEX=$O/b2/LPC1768/Debug/fw_ksn_tws.hex bash "$P/bench/host_tests.sh" > "$O/log/host_tests.txt" 2>&1
  n=$(grep -c "ALL PASS" "$O/log/host_tests.txt"); b=$(grep -v "ALL PASS" "$O/log/host_tests.txt" | grep -vc "^ld: warning: reducing alignment")
  res 0_host_tests "$([ "$b" = 0 ] && [ "$n" -ge 32 ] && echo OK || echo FAIL) host_tests: $n sets ALL PASS, $b other line(s)" ) &
if [ "$MODE" = full ]; then
  ( { cd "$P/LPC1768"; for f in *.c boot/*.c; do [ $f = wdt.c ] || echo "1768 $f"; done; cd ../LPC845; for f in boot/*.c; do echo "845 $f"; done; } | xargs -P 6 -L 1 bash -c 'an $0 $1'
    grep -hE "warning:|NOT COMPILED|error:" "$O"/log/an_* | sed -E 's/:[0-9]+:[0-9]+:/:/' | sort | uniq > "$O/analyser.txt"; A=$SK/references/analyser.txt
    n=$(grep -v '^#' "$A" 2>/dev/null | sort | comm -13 - "$O/analyser.txt" | tee "$O/analyser_new.txt" | wc -l | tr -d ' ')
    res 3_analyser "$([ "$n" = 0 ] && echo OK || echo FAIL) analyser: $n new, $(wc -l < "$O/analyser.txt" | tr -d ' ') in all$([ "$n" = 0 ] || echo ", see $O/analyser_new.txt")" ) &
fi
wait
grep -qE "^#define PRODUCTION_BUILD +1" "$P/LPC1768/user_config.h" || res 2_config "NOTE PRODUCTION_BUILD is not 1: a bench build"
grep -rqE "^ *#define TEST_FAULTS" "$P"/LPC1768/*.h "$P"/LPC1768/*.c && res 2_faults "FAIL TEST_FAULTS is defined"
git -C "$P" status --porcelain | cksum | cmp -s - "$O/before" || res 4_project "FAIL the project's files changed during the run"
cat "$O"/log/res_*; B=$(cat "$O"/log/res_* | grep -c ^FAIL); W=5; [ "$MODE" = full ] && W=10; [ -f "$S" ] && W=$((W+1)); G=$(ls "$O"/log/res_[013]_* | wc -l | tr -d ' ')
[ "$G" = $W ] || { echo "FAIL $G of $W steps reported"; B=$((B+1)); }
[ $B = 0 ] && echo "PASS ($MODE, $(( $(date +%s)-T0 )) s)" || { echo "FAIL: $B step(s), logs in $O/log ($MODE, $(( $(date +%s)-T0 )) s)"; exit 1; }
