#!/bin/bash
# A Mesh outliving its GL context (Android re-enters SDL_main in one process)
# must not write into buffers a new context gave to other meshes. Builds the
# real mesh.cpp + gles2_compat.cpp and runs them over two SDL GL contexts.
# Linux; needs SDL2 dev headers and an X display (wraps itself in xvfb-run
# when there is none; Mesa's llvmpipe provides the 3.3 core context).
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT=$(mktemp -d /tmp/newtonia-mesh-build.XXXXXX)
trap 'rm -rf "$OUT"' EXIT
SDL_CFLAGS=$(sdl2-config --cflags 2>/dev/null || echo -I/usr/include/SDL2)
SDL_LIBS=$(sdl2-config --libs 2>/dev/null || echo -lSDL2)
${CXX:-g++} -Wall -std=c++11 -I. $SDL_CFLAGS \
    test/unit/mesh_context_test.cpp mesh.cpp gles2_compat.cpp \
    $SDL_LIBS -lGL -lm -o "$OUT/mesh_context_test"
if [ -z "${DISPLAY:-}" ] && command -v xvfb-run >/dev/null; then
  xvfb-run -a -s "-screen 0 640x480x24" "$OUT/mesh_context_test"
else
  "$OUT/mesh_context_test"
fi
