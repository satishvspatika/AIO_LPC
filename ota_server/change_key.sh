#!/bin/bash
# Changes the key the office commands are signed with (19 Dec 2026). Run as root on the office server:
#
#   ./change_key.sh         asks for the new key (paste it; it is not shown), keeps the present one as the old one
#   ./change_key.sh done    takes the old key out, once the Commands page says that no station uses it
#
# The new key is SEC_OFFICE_CMD in the AIO9 project's secrets.h. On the Mac, in that folder, this copies it:
#   sed -n 's/^#define SEC_OFFICE_CMD "\(.*\)"/\1/p' secrets.h | tr -d '\n' | pbcopy
# Changes only ota.env (copy before it: ota.env.before) and restarts only the lpc-ota service.
set -euo pipefail
ENVF="${OTA_ENV:-/opt/lpc-ota/ota.env}"
[ -f "$ENVF" ] || { echo "$ENVF not found: is this the right server?"; exit 1; }
[ -w "$ENVF" ] || { echo "Run as root"; exit 1; }
now() { sed -n "s/^$1=//p" "$ENVF" | tail -1 | tr -d "\"' \r"; }
code() { printf '%s\n' "$1" | sha256sum | cut -c1-8; }
CUR=$(now LPCOTA_CMD_KEY); OLD=$(now LPCOTA_CMD_KEY_OLD)

if [ "${1:-}" = "done" ]; then
    [ -n "$OLD" ] || { echo "There is no old key: nothing to do"; exit; }
    NEW=$CUR; KEEP=""
else
    [ -z "$OLD" ] || { echo "An old key is still kept: finish that change first (./change_key.sh done)"; exit 1; }
    read -rsp "Paste the new key and press Enter (it is not shown): " NEW; echo
    NEW=$(printf '%s' "$NEW" | tr -d " \"'\r\t")
    [[ "$NEW" =~ ^[0-9a-f]{64}$ ]] || { echo "Not a key (64 digits 0-9 a-f): nothing changed"; exit 1; }
    [ "$NEW" != "$CUR" ] || { echo "That is the key in use already: nothing changed"; exit; }
    KEEP=$CUR
fi
umask 077
cp -p "$ENVF" "$ENVF.before"
TMP=$(mktemp "$ENVF.XXXXXX"); trap 'rm -f "$TMP"' EXIT
{ sed '/^LPCOTA_CMD_KEY=/d;/^LPCOTA_CMD_KEY_OLD=/d' "$ENVF"; [ -z "$(tail -c1 "$ENVF")" ] || echo
  echo "LPCOTA_CMD_KEY=$NEW"; [ -z "$KEEP" ] || echo "LPCOTA_CMD_KEY_OLD=$KEEP"; } > "$TMP"
cat "$TMP" > "$ENVF"            # in place: its owner and rights stay
echo "Key check code: $(code "$NEW")${KEEP:+ (before: $(code "$KEEP"), kept as the old one)}"
[ -z "${OTA_ENV:-}" ] || exit 0     # test
systemctl restart lpc-ota; sleep 2
if systemctl is-active --quiet lpc-ota; then echo "lpc-ota is running"; else
    echo "lpc-ota did NOT start: putting the settings back"; cat "$ENVF.before" > "$ENVF"; systemctl restart lpc-ota; exit 1; fi
