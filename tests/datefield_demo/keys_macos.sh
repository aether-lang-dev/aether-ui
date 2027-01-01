#!/usr/bin/env bash
# keys_macos.sh BIN: keys_macos.m in datefield_demo. Ends with the app.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
lib="$(mktemp -d)/keys.dylib"
clang -fobjc-arc -dynamiclib "$here/keys_macos.m" -o "$lib" -framework Cocoa || exit 1
DYLD_INSERT_LIBRARIES="$lib" "$1" & app=$!
( sleep 30; kill "$app" 2>/dev/null ) > /dev/null 2>&1 & guard=$!
wait "$app"; rc=$?
kill "$guard" 2>/dev/null; wait "$guard" 2>/dev/null
rm -f "$lib"; rmdir "$(dirname "$lib")"
exit $rc
