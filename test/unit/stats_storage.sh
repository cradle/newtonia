#!/bin/bash
# Linux; only SDL2 development headers/library are required.
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT=$(mktemp -d /tmp/newtonia-stats-build.XXXXXX)
trap 'rm -rf "$OUT"' EXIT
${CXX:-g++} -Wall -std=c++11 -I. $(sdl2-config --cflags) \
    test/unit/stats_storage_test.cpp stats.cpp atomic_file.cpp cloud_sync.cpp \
    $(sdl2-config --libs) -o "$OUT/stats_storage_test"
SDL_VIDEODRIVER=dummy "$OUT/stats_storage_test"
