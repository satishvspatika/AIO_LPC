#!/bin/bash
# The unit's hourly question (ota_test writes it to hour.txt) against ota_server/lpc_ota.py on this computer
O=$1; R=$(cd "$(dirname "$0")/.." && pwd); D=$(mktemp -d $O/srv.XXXX); P=5083; U=http://127.0.0.1:$P; bad=0
export LPCOTA_DATA=$D LPCOTA_PORT=$P LPCOTA_BIND=127.0.0.1 LPCOTA_PASSWORD=testonly LPCOTA_CMD_KEY=$2 PYTHONDONTWRITEBYTECODE=1
python3 $R/ota_server/lpc_ota.py > $D/log 2>&1 & SP=$!; trap 'kill $SP 2>/dev/null' EXIT
for i in $(seq 50); do curl -s -o /dev/null $U/login && break; sleep 0.1; done
Q=$(cat $O/hour.txt); T=$(sed 's/.*&p=\([0-9]*\)&.*/\1/' <<< "$Q")
is() { if [ "$2" != "$3" ]; then echo "FAILED hourly_test: $1: got '$2' want '$3'"; bad=1; fi; }
db() { sqlite3 -cmd '.timeout 3000' $D/ota.db "$1"; }
is "not on the page yet" "$(curl -s "$U$Q")" "CMD NONE"
curl -s "$U/lpc/check?id=001922&p=$T&cc=00000000&v=7.07&c=AAAA1111&s=0&t=00000000&w=0" > /dev/null
is "wrong signature answered" "$(curl -s "$U$(sed 's/&h=..../\&h=0000/' <<< "$Q")")" "CMD NONE"
is "... and not taken" "$(db 'select hourly from stations')" ""
is "answer" "$(curl -s "$U$Q")" "CMD NONE"
is "values taken" "$(db 'select hourly from stations')" "$(sed 's/.*&u=//' <<< "$Q")"
curl -s -c $D/jar -o /dev/null $U/login -d user=admin -d password=testonly
is "on the station page" "$(curl -s -b $D/jar "$U/s?k=$(db 'select key from stations')" | grep -c "3 waiting, battery 12.60 V")" 1
is "no commands for an LPC" "$(curl -s -b $D/jar "$U/?tab=commands" | grep -c 'LPC comes later')" 1
[ $bad = 0 ] && echo "ALL PASS: hourly_test (the unit's question on the real office page)"
