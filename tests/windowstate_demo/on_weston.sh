#!/usr/bin/env bash
# on_weston.sh BIN PORT [SPEC]: the window state spec, or another, on a real Wayland desktop with
# no screen (weston's headless backend). Xvfb has no window manager, so nothing
# there is ever maximised or given the whole screen.
set -u
here="$(cd "$(dirname "$0")/../.." && pwd)"
run="$(mktemp -d)"; chmod 700 "$run"
export XDG_RUNTIME_DIR="$run"
weston --backend=headless --width=1280 --height=900 --socket=aeui --idle-time=0 > "$run/weston.log" 2>&1 &
weston=$!
for _ in $(seq 1 50); do [ -S "$run/aeui" ] && break; sleep 0.1; done
# GTK's Vulkan renderer, its default where there is a Vulkan driver, crashes on
# this backend with a bare GTK window (GTK 4 on Arch, 2026-12-24): use OpenGL's.
GSK_RENDERER="${GSK_RENDERER:-ngl}" GDK_BACKEND=wayland WAYLAND_DISPLAY=aeui AETHER_UI_TEST_PORT="$2" "$1" > "$run/app.log" 2>&1 &
app=$!
for _ in $(seq 1 50); do curl -sf -o /dev/null "http://127.0.0.1:$2/widgets" && break; sleep 0.1; done
WINDOW_STATES=1 UI_SPEC="${3:-windowstate_demo/spec_windowstate_demo}" "$here/tests/run_spec.sh" "$2"
rc=$?
kill "$app" "$weston" 2>/dev/null
wait 2>/dev/null
[ $rc -eq 0 ] || tail -5 "$run/weston.log" "$run/app.log"
rm -f "$run"/*.log "$run"/aeui* 2>/dev/null
rmdir "$run" 2>/dev/null
exit $rc
