#!/usr/bin/env python3
"""files_x11.py BIN PORT: files and a picture on the real clipboard, which the
driver's own buffer goes round. One copy of the demo puts them on it, and
another program, a second copy, pastes them; then text takes their place. With
xclip there, also the formats that are not PNG, and what others get of ours.
Needs an X server of its own (it writes the clipboard).
Exit 0 pass, 1 fail, 77 skipped."""
import json, os, shutil, struct, subprocess, sys, tempfile, time, urllib.request as url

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
    # A picture: ours to both, then text in its place.
    click(PORT, "Copy a picture")
    for port, who in ((PORT, "the same program"), (PORT + 1, "another program")):
        click(port, "Paste a picture")
        if not why and said(port) != "picture: 5 x 3": why = f"{who} pasted: {said(port)}"
    click(PORT + 1, "Paste files")
    if not why and said(PORT + 1) != "files: 0": why = "a picture was read as files: " + said(PORT + 1)
    if shutil.which("xclip"):
        clip = ["xclip", "-selection", "clipboard", "-t"]
        got = subprocess.run(clip + ["image/png", "-o"], capture_output=True, timeout=10).stdout
        if not why and got[:8] != b"\x89PNG\r\n\x1a\n": why = f"xclip got {got[:16]!r} of our picture"
        # A bitmap, 6 x 4, 24 bits, as an old program leaves one.
        bmp = b"BM" + struct.pack("<IIIIiiHHIIiiII", 54 + 80, 0, 54, 40, 6, 4, 1, 24, 0, 80, 0, 0, 0, 0) + b"\x20" * 80
        with tempfile.NamedTemporaryFile(suffix=".bmp") as f:
            f.write(bmp); f.flush()
            subprocess.run(clip + ["image/bmp", "-i", f.name], timeout=10, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        click(PORT, "Paste a picture")
        if not why and said(PORT) != "picture: 6 x 4": why = "a bitmap was pasted as: " + said(PORT)
    else: print("  SKIP xclip is not here: PNG between our own two only")
    click(PORT, "Write 'aether'"); click(PORT + 1, "Paste a picture")
    if not why and said(PORT + 1) != "no picture": why = "a picture, after text took its place: " + said(PORT + 1)
finally:
    for a in apps: a.kill()
print(f"  FAIL files and pictures on the clipboard: {why}" if why else "  PASS files and pictures on the clipboard, between two programs")
sys.exit(1 if why else 0)
