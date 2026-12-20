#!/bin/bash
# payload_version.sh — print the payload's VERSION line: the repo's VERSION file,
# "+g<commit>", and "-dirty" when the working tree has uncommitted changes.
# Used by make_card.sh and build_clean_app.sh (PC, WSL; works as root too).
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
V=$(tr -d '\r\n' < "$REPO/VERSION")
G="git -c safe.directory=* -C $REPO"
H=$($G rev-parse --short HEAD 2>/dev/null) || { echo "$V+nogit"; exit 0; }
$G diff --quiet HEAD -- 2>/dev/null && echo "$V+g$H" || echo "$V+g$H-dirty"
