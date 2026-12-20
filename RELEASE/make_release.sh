#!/bin/bash
# The release tool is the lpc-release skill (20 Dec 2026). This passes everything on to it:
#   RELEASE/make_release.sh help        every option
#   RELEASE/make_release.sh build       compile, test and fill Antigravity/RELEASE/LPC/<version>/
#   RELEASE/make_release.sh email       notes as PDF and the zip to attach
exec python3 "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/.claude/skills/lpc-release/scripts/release.py" "$@"
