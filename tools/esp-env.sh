#!/usr/bin/env bash
# Run a command inside the ESP-IDF environment, with access to the board's serial port.
#
#   tools/esp-env.sh idf.py build
#   tools/esp-env.sh idf.py -p /dev/ttyACM0 flash
#   tools/esp-env.sh esptool --port /dev/ttyACM0 flash-id
#
# ESP-IDF lives in $HOME/esp/esp-idf (override with the ESP_IDF_DIR variable).
#
# Until a logout or reboot has applied the "uucp" group membership, this script
# also detours through `newgrp uucp`, so that /dev/ttyACM0 can be opened.
#
# Note: the command's stdin is closed. For anything interactive (for example
# `idf.py monitor`), open a terminal and load the environment yourself:
#   . ~/esp/esp-idf/export.sh
set -euo pipefail

[ $# -ge 1 ] || { echo "usage: $0 <command> [args...]" >&2; exit 2; }
idf_dir="${ESP_IDF_DIR:-$HOME/esp/esp-idf}"

# Load ESP-IDF quietly, then run the requested command.
cmd=". '$idf_dir/export.sh' >/dev/null 2>&1 || { echo 'Could not load the ESP-IDF environment from $idf_dir' >&2; exit 99; }; "
for arg in "$@"; do cmd+=" $(printf '%q' "$arg")"; done

if id -nG | tr ' ' '\n' | grep -qx uucp; then
    exec bash -c "$cmd"
fi

# The command text travels in an environment variable so that it is parsed
# by bash only. It must not pass through the login shell (fish) unquoted.
RUN_CMD="$cmd" exec newgrp uucp <<< "exec bash -c 'eval \"\$RUN_CMD\"'"
