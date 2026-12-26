#!/usr/bin/env bash
# What a consumer outside aeb builds with: `import ui` alone, and
# tools/ui-flags for a build that drives aetherc and the C compiler itself.
#
#   tests/test_ui_flags.sh            check every ui-flags arm's answers, then
#                                     build examples/counter twice as a plain
#                                     `ae build` consumer would (RexxAE's Draw
#                                     does), with nothing but --lib:
#                                     build/import_ui_consumer/app_prod (no
#                                     driver) and .../app_driver
#                                     (-DAETHER_UI_WITH_DRIVER)
#   tests/test_ui_flags.sh PORT       the driver build's check, for ci.sh's
#                                     run_server_test: /widgets answers on PORT
#
# The builds name no backend file, framework or pkg-config package: ui/module.ae
# brings them. ci.sh launches both, and requires the driver build to answer and
# the prod build to open no port.

set -u
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
UF="$ROOT/tools/ui-flags"
FAIL=0
fail() { echo "  FAIL $*"; FAIL=$((FAIL + 1)); }

if [ $# -ge 1 ]; then
    body="$(curl -sf -m 3 "http://127.0.0.1:$1/widgets")" || { echo "  FAIL driver build: /widgets did not answer on $1"; exit 1; }
    case "$body" in
        *'"type":"button"'*) echo "  OK   driver build answers /widgets (the counter's buttons are there)" ;;
        *) echo "  FAIL driver build: /widgets answered without the counter's buttons"; exit 1 ;;
    esac
    exit 0
fi

# -- Every arm's answer, from this one host (UI_FLAGS_UNAME stands in for
#    uname). Linux is checked for real only where pkg-config knows gtk4.
for pair in Darwin:appkit MINGW64_NT-10.0:win32 Linux:gtk4 FreeBSD:gtk4; do
    os="${pair%%:*}"; want="${pair##*:}"
    got="$(UI_FLAGS_UNAME="$os" "$UF" --os)" || { fail "--os on $os"; continue; }
    [ "$got" = "$want" ] || fail "--os on $os: '$got', expected '$want'"
    if [ "$want" = gtk4 ] && ! pkg-config --exists gtk4 epoxy 2>/dev/null; then
        # No GTK here: the queries must refuse, naming what is missing.
        if err="$(UI_FLAGS_UNAME="$os" "$UF" --libs 2>&1 >/dev/null)"; then
            fail "--libs on $os without gtk4 succeeded"
        else
            case "$err" in *"pkg-config"*) ;; *) fail "--libs on $os without gtk4 said '$err'" ;; esac
        fi
        continue
    fi
    for d in "" --driver; do
        src="$(AETHER_UI_WITH_DRIVER= UI_FLAGS_UNAME="$os" "$UF" --sources $d)" || { fail "--sources $d on $os"; continue; }
        for f in $src; do [ -f "$f" ] || fail "--sources $d on $os lists $f, which does not exist"; done
        case "$d:$src" in
            :*aether_ui_test_server.c*) fail "--sources on $os links the driver without --driver" ;;
            --driver:*aether_ui_no_control.c*) fail "--sources --driver on $os still lists no_control" ;;
        esac
    done
    "$UF" --help >/dev/null || fail "--help"
done
UI_FLAGS_UNAME=Plan9 "$UF" --libs >/dev/null 2>&1; [ $? -eq 1 ] || fail "an OS with no backend does not exit 1"
"$UF" >/dev/null 2>&1; [ $? -eq 2 ] || fail "no query does not exit 2"
"$UF" --libs --cflags >/dev/null 2>&1; [ $? -eq 2 ] || fail "two queries do not exit 2"
[ "$FAIL" -eq 0 ] && echo "  OK   ui-flags answers on appkit, win32 and gtk4 (or refuses without GTK)"

# -- The consumer build: examples/counter as a plain `ae build`, `import ui`
#    and --lib only: no aether.toml, no --extra, no flags query.
OUT="$ROOT/build/import_ui_consumer"
rm -rf "$OUT"; mkdir -p "$OUT"
cp "$ROOT/examples/counter/counter.ae" "$OUT/app.ae"
for mode in prod driver; do
    d=(); [ "$mode" = driver ] && d=(-DAETHER_UI_WITH_DRIVER)
    if ( cd "$OUT" && ae build app.ae --lib "$ROOT" --lib "$ROOT/deps/ae2d" ${d[@]+"${d[@]}"} -o "$OUT/app_$mode" ) > "$OUT/build_$mode.log" 2>&1; then
        echo "  OK   plain ae build, import ui alone ($mode)"
    else
        fail "plain ae build, import ui alone ($mode)"
        tail -15 "$OUT/build_$mode.log" | sed 's/^/       /'
    fi
done
exit "$FAIL"
