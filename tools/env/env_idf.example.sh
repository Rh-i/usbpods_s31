#!/bin/sh
# Portable ESP-IDF environment example.
# Usage:
#   export IDF_PATH=/path/to/esp-idf
#   . ./env_idf.example.sh
#
# If IDF_PATH is not set, common install locations are tried. ESP-IDF's
# export.sh is sourced when present; otherwise idf.py is forwarded through
# the Python entry point.

if [ -z "${IDF_PATH:-}" ]; then
    for candidate in "$HOME/esp/esp-idf" "$HOME/.espressif/v6.1.1/esp-idf"; do
        if [ -f "$candidate/export.sh" ]; then
            IDF_PATH="$candidate"
            break
        fi
    done
fi

if [ -z "${IDF_PATH:-}" ] || [ ! -f "$IDF_PATH/tools/idf.py" ]; then
    echo "ESP-IDF not found. Set IDF_PATH to the ESP-IDF checkout." >&2
    return 1 2>/dev/null || exit 1
fi
export IDF_PATH
if [ -f "$IDF_PATH/export.sh" ]; then
    # shellcheck disable=SC1090
    . "$IDF_PATH/export.sh"
fi

idf.py() {
    python "$IDF_PATH/tools/idf.py" "$@"
}
