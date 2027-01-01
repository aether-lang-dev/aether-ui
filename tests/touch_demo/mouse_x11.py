#!/usr/bin/env python3
"""mouse_x11.py BIN PORT: a real mouse drags touch_demo's box, by X11's XTEST.

The box moves as it is dragged, so its on_drag must go by the pointer's place
and not the box's own. The driver's /drag calls the closure itself and cannot
see that; XTEST's pointer goes through GTK's event dispatch. (Not Broadway,
which holds a mouse's moves back until its release.) Run under an X server
(ci.sh wraps it in xvfb-run). Exit 0 pass, 1 fail, 77 skipped (no libXtst)."""
import ctypes, json, os, subprocess, sys, time, urllib.request as url

BIN, PORT = sys.argv[1], sys.argv[2]
try:
    X, T = ctypes.CDLL("libX11.so.6"), ctypes.CDLL("libXtst.so.6")
except OSError:
    print("  SKIP no libXtst"); sys.exit(77)
X.XOpenDisplay.restype = ctypes.c_void_p
X.XDefaultRootWindow.restype = ctypes.c_ulong
X.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
d = X.XOpenDisplay(None)
if not d:
    print("  SKIP no X display"); sys.exit(77)
d = ctypes.c_void_p(d)

def move(x, y):
    T.XTestFakeMotionEvent(d, -1, int(x), int(y), 0); X.XFlush(d); time.sleep(0.05)
def button(down):
    T.XTestFakeButtonEvent(d, 1, down, 0); X.XFlush(d); time.sleep(0.05)

def app_window():
    """Where the widest window on the display is: there is no window manager."""
    r, p, n = ctypes.c_ulong(), ctypes.c_ulong(), ctypes.c_uint()
    kids = ctypes.POINTER(ctypes.c_ulong)()
    X.XQueryTree(d, ctypes.c_ulong(X.XDefaultRootWindow(d)), ctypes.byref(r), ctypes.byref(p),
                 ctypes.byref(kids), ctypes.byref(n))
    best = (0, 0, 0)
    for i in range(n.value):
        x, y = ctypes.c_int(), ctypes.c_int()
        w, h, b, depth = (ctypes.c_uint() for _ in range(4))
        X.XGetGeometry(d, ctypes.c_ulong(kids[i]), ctypes.byref(r),
                       *(ctypes.byref(v) for v in (x, y, w, h, b, depth)))
        best = max(best, (w.value, x.value, y.value))
    return best[1], best[2]

def widgets():
    return json.loads(url.urlopen(f"http://127.0.0.1:{PORT}/widgets", timeout=5).read())
def box_says(head="box "):
    return next((w["text"] for w in widgets() if str(w.get("text")).startswith(head)), None)

bad = []
def expect(what, want, head="box "):
    end, got = time.time() + 3.0, None
    while time.time() < end:
        got = box_says(head)
        if got == want: return
        time.sleep(0.05)
    bad.append(f"{what}: want '{want}', got '{got}'")

app = subprocess.Popen([BIN], env=dict(os.environ, GDK_BACKEND="x11", AETHER_UI_TEST_PORT=PORT),
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    for _ in range(80):
        try: widgets(); break
        except OSError: time.sleep(0.25)
    time.sleep(1)
    box = [w for w in widgets() if w.get("type") == "canvas"][3]
    ox, oy = app_window()
    x, y = ox + box["x"] + 25, oy + box["y"] + 25
    move(x, y); button(1)
    for i in range(1, 11):
        move(x + 10 * i, y + 3 * i)
        expect(f"step {i}", f"box moved {10 * i},{3 * i}")
    button(0)
    expect("let go", "box moved 100,30")
    # A press that does not move, on the canvas above: a 0 and a 2.
    pad = [w for w in widgets() if w.get("type") == "canvas"][1]
    move(ox + pad["x"] + 20, oy + pad["y"] + 20); button(1); button(0)
    expect("a still press", "drags began 1 ended 1 called off 0", "drags ")
finally:
    app.terminate(); app.wait()
for b in bad: print("  FAIL " + b)
if not bad: print("  OK   a box dragged by a real mouse keeps up with it")
sys.exit(1 if bad else 0)
