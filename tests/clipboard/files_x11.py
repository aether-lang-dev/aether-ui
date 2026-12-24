#!/usr/bin/env python3
"""files_x11.py BIN PORT: files on the real clipboard, which the driver's own
buffer goes round. One copy of the demo puts two files on it, and another
program, a second copy, pastes them; then text takes their place.
Needs an X server of its own (it writes the clipboard).
Exit 0 pass, 1 fail, 77 skipped."""
import json, os, subprocess, sys, time, urllib.request as url

BIN, PORT = sys.argv[1], int(sys.argv[2])
if not os.environ.get("DISPLAY"):
    print("  SKIP no X display"); sys.exit(77)
def ask(port, path, method="GET"):
    return url.urlopen(url.Request(f"http://127.0.0.1:{port}{path}", method=method), timeout=5).read().decode()
def widgets(port): return [w for w in json.loads(ask(port, "/widgets")) if w.get("text")]
def click(port, t):
    ask(port, f"/widget/{[w['id'] for w in widgets(port) if w['text'] == t][0]}/click", "POST"); time.sleep(0.8)
def said(port): return widgets(port)[0]["text"]

env = {k: v for k, v in os.environ.items() if k not in ("AETHER_UI_HEADLESS", "AETHER_UI_TEST_CLIPBOARD")}
env["GTK_A11Y"] = "none"
apps, why = [], ""
try:
    for port in (PORT, PORT + 1):
        apps.append(subprocess.Popen([BIN], env={**env, "AETHER_UI_TEST_PORT": str(port)},
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        for _ in range(80):
            try: ask(port, "/widgets"); break
            except OSError: time.sleep(0.1)
    both = "files: 2 [/etc/hosts] [/tmp/two words \u00e9.txt]"
    click(PORT, "Copy files")
    if said(PORT) != "copied files: 1": why = "the copy: " + said(PORT)
    for port, who in ((PORT, "the same program"), (PORT + 1, "another program")):
        click(port, "Paste files")
        if not why and said(port) != both: why = f"{who} pasted: {said(port)}"
    click(PORT + 1, "Read")
    if not why and said(PORT + 1) != "read: []": why = "files were read as text: " + said(PORT + 1)
    click(PORT, "Write 'aether'"); click(PORT + 1, "Paste files")
    if not why and said(PORT + 1) != "files: 0": why = "files, after text took their place: " + said(PORT + 1)
finally:
    for a in apps: a.kill()
print(f"  FAIL files on the clipboard: {why}" if why else "  PASS files on the clipboard, between two programs")
sys.exit(1 if why else 0)
