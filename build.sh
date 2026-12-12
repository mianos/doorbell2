#!/usr/bin/env bash
# Build wrapper. ESP-IDF is not installed on the Mac: this runs on the
# esp-builder container (see AGENTS.md). Override the install with IDF_PATH.
set -e
export IDF_PATH=${IDF_PATH:-/home/esp/esp-idf-6.0}
if [ ! -f "$IDF_PATH/export.sh" ]; then
    echo "build.sh: no ESP-IDF at $IDF_PATH" >&2
    echo "build.sh: on the Mac rsync the tree to esp-builder first (AGENTS.md)" >&2
    exit 1
fi
. "$IDF_PATH/export.sh" >/dev/null 2>&1
cd "$(dirname "$0")"
idf.py build 2>&1 | tee /tmp/doorbell3_build.log | tail -n 60
