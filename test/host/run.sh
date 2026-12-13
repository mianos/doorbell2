#!/usr/bin/env bash
# Build and run the host-side unit tests (no hardware / ESP-IDF required).
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
OUT="$(mktemp -d)"

# The LD2450 decoder now lives in mianesp (components/ld2450) with its own
# test, so this harness only covers what stays in this repo.

g++ -std=c++17 -Wall -Wextra \
    -I"$ROOT/main" \
    "$HERE/test_tts_request.cpp" \
    -o "$OUT/test_tts_request"

"$OUT/test_tts_request"
