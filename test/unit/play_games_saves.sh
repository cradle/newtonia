#!/bin/bash
# PlayGamesSaves' scheduler across a relaunch in one process (PR #652
# review): the real class, compiled for the JVM against hand-written stubs
# of the Android and Play Games APIs (test/unit/play_games_saves/stubs),
# its three natives redirected to a recorder. Needs a JDK (javac + java).
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT=$(mktemp -d /tmp/newtonia-pgs.XXXXXX)
trap 'rm -rf "$OUT"' EXIT
T=test/unit/play_games_saves
SRC=android/app/src/main/java/org/newtonia/PlayGamesSaves.java
mkdir -p "$OUT/src/org/newtonia"
# The natives become calls into the recorder. Each sed must hit exactly
# once, so a renamed native fails here instead of silently testing nothing.
python3 - "$SRC" "$OUT/src/org/newtonia/PlayGamesSaves.java" <<'PY'
import sys
s = open(sys.argv[1]).read()
for old, new in [
    ("private static native void nativeCloudData(byte[] data, int launch);",
     "private static void nativeCloudData(byte[] data, int launch) { SavesNative.cloudData(data, launch); }"),
    ("private static native byte[] nativeMergeBundles(byte[] a, byte[] b);",
     "private static byte[] nativeMergeBundles(byte[] a, byte[] b) { return SavesNative.mergeBundles(a, b); }"),
    ("private static native void nativeSyncFailed(int launch);",
     "private static void nativeSyncFailed(int launch) { SavesNative.syncFailed(launch); }"),
]:
    if s.count(old) != 1:
        sys.exit("play_games_saves.sh: native declaration not found: " + old)
    s = s.replace(old, new)
open(sys.argv[2], "w").write(s)
PY
javac -nowarn -d "$OUT/classes" $(find "$T/stubs" "$T/harness" -name '*.java') \
    "$OUT/src/org/newtonia/PlayGamesSaves.java"
fail=0
for s in cold auth-pending open-parks auth-fails; do
  java -cp "$OUT/classes" org.newtonia.PlayGamesSavesTest "$s" > "$OUT/$s.log" 2>&1 || fail=1
  grep -E "^(FAIL|PlayGamesSavesTest|unknown)" "$OUT/$s.log" || { cat "$OUT/$s.log"; fail=1; }
done
exit $fail
