#!/usr/bin/env python3
"""held_key_x11.py BIN PORT: Ctrl held down on the X keyboard (XTEST) while the
driver scrolls a canvas with no ?mods=. The handler's modifiers() must answer
none: a spec's plain click was a Ctrl-click when somebody at the machine was
typing. Run it under an X server of its own (ci.sh: xvfb-run), since the key
really is held. Exit 0 pass, 1 fail, 77 skipped (no libXtst)."""
import ctypes, json, os, subprocess, sys, time, urllib.request as url

BIN, PORT = sys.argv[1], sys.argv[2]
try:
    X, T = ctypes.CDLL("libX11.so.6"), ctypes.CDLL("libXtst.so.6")
except OSError:
    print("  SKIP no libXtst"); sys.exit(77)
X.XOpenDisplay.restype = ctypes.c_void_p
X.XDefaultRootWindow.restype = ctypes.c_ulong
d = ctypes.c_void_p(X.XOpenDisplay(None))
if not d.value:
    print("  SKIP no X display"); sys.exit(77)
ctrl = X.XKeysymToKeycode(d, ctypes.c_ulong(0xFFE3))      # Control_L

def key(down):
    T.XTestFakeKeyEvent(d, ctrl, down, ctypes.c_ulong(0)); X.XSync(d, 0)

def held():
    a, b, m = ctypes.c_ulong(), ctypes.c_ulong(), ctypes.c_uint()
    n = [ctypes.c_int() for _ in range(4)]
    X.XQueryPointer(d, ctypes.c_ulong(X.XDefaultRootWindow(d)), ctypes.byref(a), ctypes.byref(b),
                    *[ctypes.byref(i) for i in n], ctypes.byref(m))
    return bool(m.value & 4)

def ask(path, method="GET"):
    r = url.Request(f"http://127.0.0.1:{PORT}{path}", method=method)
    return url.urlopen(r, timeout=5).read().decode()

def keys_after(path):
    ask(path, "POST")
    return next(w["text"] for w in json.loads(ask("/widgets")) if str(w.get("text")).startswith("moves"))

app = subprocess.Popen([BIN], env=dict(os.environ, AETHER_UI_TEST_PORT=PORT),
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
bad = []
try:
    for _ in range(80):
        try: ask("/widgets"); break
        except OSError: time.sleep(0.25)
    time.sleep(0.5)
    key(1); time.sleep(0.2)
    if not held(): bad.append("the X server does not hold Ctrl: nothing was tested")
    for q, want in (("", 0), ("&mods=1", 1), ("", 0)):
        got = keys_after("/canvas/1/scroll?dx=0&dy=-1" + q)
        if got != f"moves 16, keys {want}": bad.append(f"Ctrl held, asked for {want}: {got}")
finally:
    key(0); app.terminate(); app.wait()
for b in bad: print("  FAIL " + b)
if not bad: print("  OK   Ctrl held on the keyboard is not the driver's")
sys.exit(1 if bad else 0)
