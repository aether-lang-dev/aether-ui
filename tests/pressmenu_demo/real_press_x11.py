#!/usr/bin/env python3
"""real_press_x11.py BIN PORT: a press menu chosen from with the X pointer
itself (XTEST): pressed on the desk, moved over the menu that opens, let go.
GTK leaves the press with the desk's canvas, so only canvas_pass_press can
bring it to the menu. Run it under an X server of its own (ci.sh: xvfb-run),
since the pointer really moves. Exit 0 pass, 1 fail, 77 skipped (no libXtst)."""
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
root = ctypes.c_ulong(X.XDefaultRootWindow(d))

def window_at():
    """Where the app's window is: the pointer over it, in both frames."""
    r, w = ctypes.c_ulong(), ctypes.c_ulong()
    n = [ctypes.c_int() for _ in range(4)]
    m = ctypes.c_uint()
    X.XQueryPointer(d, root, ctypes.byref(r), ctypes.byref(w), *[ctypes.byref(i) for i in n], ctypes.byref(m))
    if not w.value: return None
    X.XQueryPointer(d, w, ctypes.byref(r), ctypes.byref(ctypes.c_ulong()), *[ctypes.byref(i) for i in n], ctypes.byref(m))
    return n[0].value - n[2].value, n[1].value - n[3].value

def move(x, y):
    T.XTestFakeMotionEvent(d, -1, int(x), int(y), ctypes.c_ulong(0)); X.XSync(d, 0); time.sleep(0.15)

def button(n, down):
    T.XTestFakeButtonEvent(d, n, down, ctypes.c_ulong(0)); X.XSync(d, 0); time.sleep(0.3)

def ask(path):
    return url.urlopen(f"http://127.0.0.1:{PORT}{path}", timeout=5).read().decode()

def says():
    return next(w["text"] for w in json.loads(ask("/widgets"))
                if str(w.get("text")).startswith(("press", "menu", "over", "chose")))

app = subprocess.Popen([BIN], env=dict(os.environ, AETHER_UI_TEST_PORT=PORT),
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
bad = []
try:
    for _ in range(80):
        try: ask("/widgets"); break
        except OSError: time.sleep(0.25)
    time.sleep(1.0)
    desk = next(w for w in json.loads(ask("/widgets")) if w["type"] == "canvas")
    at = None
    for x, y in ((200, 150), (400, 300), (800, 500), (100, 100)):
        move(x, y); at = window_at()
        if at: break
    if not at: bad.append("the window is not on the screen: nothing was tested")
    else:
        # GTK's own shadow lies round the window it draws; the driver's 0,0 is the content's.
        ox, oy = at[0] + desk["x"] + 100, at[1] + desk["y"] + 100
        move(ox, oy)
        button(1, 1)
        if says() != "menu open": bad.append(f"the press opened no menu: {says()}")
        move(ox + 5, oy + 20); move(ox + 6, oy + 24)
        if says() != "over Shape": bad.append(f"moved over the second row: {says()}")
        button(1, 0)
        if says() != "chose Shape": bad.append(f"let go over it: {says()}")
finally:
    app.terminate(); app.wait()
for b in bad: print("  FAIL " + b)
if not bad: print("  OK   a menu that opened at a press, chosen from by letting it go")
sys.exit(1 if bad else 0)
