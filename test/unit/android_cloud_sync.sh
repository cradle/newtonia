#!/bin/bash
# The Android cloud-save launch hold across relaunches in one process
# (android_cloud_sync.cpp, PR #652 review): built for the host with the
# Android defines against a fake JNIEnv. Linux; needs SDL2 development
# headers and a JDK's jni.h.
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT=$(mktemp -d /tmp/newtonia-acs-build.XXXXXX)
trap 'rm -rf "$OUT"' EXIT
JNI_H=$(find /usr/lib/jvm "${JAVA_HOME:-/nonexistent}" -name jni.h 2>/dev/null | head -1)
[ -n "$JNI_H" ] || { echo "android_cloud_sync.sh: no jni.h (install a JDK)"; exit 1; }
JNIDIR=$(dirname "$JNI_H")
SDL_CFLAGS=$(sdl2-config --cflags 2>/dev/null || echo -I/usr/include/SDL2)
SDL_LIBS=$(sdl2-config --libs 2>/dev/null || echo -lSDL2)
${CXX:-g++} -Wall -std=c++11 -D__ANDROID__ -DPLAY_GAMES_BUILD -I. \
    -I"$JNIDIR" -I"$JNIDIR/linux" $SDL_CFLAGS \
    test/unit/android_cloud_sync_test.cpp android_cloud_sync.cpp \
    cloud_sync_core.cpp atomic_file.cpp \
    -Wl,--wrap=SDL_GetTicks $SDL_LIBS -o "$OUT/android_cloud_sync_test"
"$OUT/android_cloud_sync_test"
