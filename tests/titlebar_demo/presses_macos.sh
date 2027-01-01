#!/usr/bin/env bash
# presses_macos.sh BIN: presses_macos.m in titlebar_demo. Ends with the app.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
lib="$(mktemp -d)/presses.dylib"
clang -fobjc-arc -dynamiclib "$here/presses_macos.m" -o "$lib" -framework Cocoa || exit 1
DYLD_INSERT_LIBRARIES="$lib" "$1" & app=$!
( sleep 30; kill "$app" 2>/dev/null ) > /dev/null 2>&1 & guard=$!
wait "$app"; rc=$?
kill "$guard" 2>/dev/null; wait "$guard" 2>/dev/null
rm -f "$lib"; rmdir "$(dirname "$lib")"
exit $rc
