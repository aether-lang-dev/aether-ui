#!/usr/bin/env python3
"""late_bar.py BIN PORT: a menu bar attached for the first time to a window
that is already up. command_demo starts with none (COMMAND_DEMO_NO_BAR) and
"Show menu bar" attaches one. On GTK4 the bar was in the model and never
drawn: a GtkApplicationWindow takes the application's menubar when it is
realized. menu_bar_shown reads the bar the window draws, so this sees it.
Exit 0 pass, 1 fail."""
import json, os, subprocess, sys, time, urllib.request as url

BIN, PORT = sys.argv[1], sys.argv[2]

def ask(path, method="GET"):
    return url.urlopen(url.Request(f"http://127.0.0.1:{PORT}{path}", method=method), timeout=5).read().decode()

def bar():
    return json.loads(ask("/menubar?window=1"))["bar"]

def press(text):
    b = next(w for w in json.loads(ask("/widgets")) if w.get("text") == text)
    ask(f"/widget/{b['id']}/click", "POST")
    time.sleep(0.5)

app = subprocess.Popen([BIN], env=dict(os.environ, AETHER_UI_TEST_PORT=PORT, COMMAND_DEMO_NO_BAR="1"),
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
bad = []
try:
    for _ in range(80):
        try: ask("/widgets"); break
        except OSError: time.sleep(0.25)
    time.sleep(0.5)
    if bar() != 0: bad.append(f"started with no bar, the window shows {bar()}")
    press("Show menu bar")
    if bar() == 0: bad.append("attached with the window up, the window shows no bar")
    press("Hide menu bar")
    if bar() != 0: bad.append("detached, the window still shows one")
    press("Show menu bar")
    if bar() == 0: bad.append("attached again, the window shows no bar")
finally:
    try: ask("/shutdown", "POST")
    except OSError: pass
    try: app.wait(timeout=5)
    except subprocess.TimeoutExpired: app.kill()
for b in bad: print("  FAIL " + b)
if not bad: print("  OK   a menu bar first attached with the window up is shown")
sys.exit(1 if bad else 0)
