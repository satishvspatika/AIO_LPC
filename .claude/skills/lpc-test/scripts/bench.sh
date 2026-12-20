#!/bin/bash
# bench.sh <station id> <until YYYY-MM-DDTHH:MM> <out folder> [--allow-cuts]      slot_rec.py with pyocd's own Python
PY=$(ls -t ~/Library/Python/*/bin/pyocd 2>/dev/null | head -1); [ -n "$PY" ] || PY=$(command -v pyocd) || { echo "pyocd is not installed"; exit 1; }
exec "$(head -1 "$PY" | sed 's/^#!//')" "$(dirname "$0")/slot_rec.py" "$@"
