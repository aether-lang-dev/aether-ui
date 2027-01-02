#!/usr/bin/env python3
"""real_dialogs_x11.py BIN PORT: GTK's own file dialogs, with a person's
keyboard (XTEST). Every other spec answers a dialog from the driver, which
says nothing about what the dialog offers.

"Open pictures" starts in a folder with a picture of each kind, a text file
and one more; Select All there takes the two pictures and nothing else, and
the app gets both paths. "Export text" with a name that has no extension gets
".txt", and when that file is there already the dialog comes back with it
rather than replacing it unasked.
Needs an X server of its own and no AETHER_UI_HEADLESS.
Exit 0 pass, 1 fail, 77 skipped."""
import ctypes, json, os, shutil, subprocess, sys, time, urllib.request as url

BIN, PORT = sys.argv[1], sys.argv[2]
try:
    X, T = ctypes.CDLL("libX11.so.6"), ctypes.CDLL("libXtst.so.6")
except OSError:
    print("  SKIP no libXtst"); sys.exit(77)
UL, P = ctypes.c_ulong, ctypes.c_void_p
X.XOpenDisplay.restype = P
X.XDefaultRootWindow.restype = UL
d = P(X.XOpenDisplay(None))
if not d.value:
    print("  SKIP no X display"); sys.exit(77)

SHIFT, CTRL, ENTER, ESC = 0xffe1, 0xffe3, 0xff0d, 0xff1b

def key(sym, *held):
    codes = [X.XKeysymToKeycode(d, UL(s)) for s in (*held, sym)]
    for c in codes: T.XTestFakeKeyEvent(d, c, 1, UL(0))
    for c in reversed(codes): T.XTestFakeKeyEvent(d, c, 0, UL(0))
    X.XSync(d, 0); time.sleep(0.06)

def type_(text):
    for ch in text: key(ord(ch))

def windows():
    r, p, n, kids = UL(), UL(), ctypes.c_uint(), ctypes.POINTER(UL)()
    X.XQueryTree(d, UL(X.XDefaultRootWindow(d)), ctypes.byref(r), ctypes.byref(p),
                 ctypes.byref(kids), ctypes.byref(n))
    out = set()
    for i in range(n.value):
        g = [ctypes.c_int(), ctypes.c_int()] + [ctypes.c_uint() for _ in range(4)]
        X.XGetGeometry(d, UL(kids[i]), ctypes.byref(r), *[ctypes.byref(v) for v in g])
        if g[2].value > 200 and g[3].value > 150: out.add(kids[i])
    return out

def ask(path, method="GET", wait=5):
    return url.urlopen(url.Request(f"http://127.0.0.1:{PORT}{path}", method=method), timeout=wait).read().decode()

def widgets(): return [w for w in json.loads(ask("/widgets")) if w.get("text")]
def said(): return [w["text"] for w in widgets()][0]

def focus(new):
    """There is no window manager to do it."""
    X.XSetInputFocus(d, UL(max(new)), 1, UL(0)); X.XSync(d, 0); time.sleep(0.4)

def dialog(button, was):
    """Click `button`, and give the keyboard to the dialog it opens."""
    wid = [w for w in widgets() if w["text"] == button][0]["id"]
    try: ask(f"/widget/{wid}/click", "POST", 1)
    except OSError: pass            # the dialog holds the click's answer back
    for _ in range(50):
        new = windows() - was
        if new:
            time.sleep(1.2)         # its folder is read in the background
            focus(new)
            return True
        time.sleep(0.1)
    return False

def closed(was):
    for _ in range(40):
        if not (windows() - was): return True
        time.sleep(0.1)
    return False

def pictures(dir, was):
    if not dialog("Open pictures", was): return "no dialog opened"
    key(ord("a"), CTRL); key(ENTER)
    if not closed(was): return "Select All and Return did not close it"
    time.sleep(0.4)
    want = {f"{dir}/a.png", f"{dir}/B.JPG"}
    got = said().split(" ")
    return "" if got[:2] == ["files:", "2"] and set(got[2:]) == want else f"got {said()}"

def cancelled(dir, was):
    if not dialog("Open pictures", was): return "no dialog opened"
    key(ESC)
    if not closed(was): return "Escape did not close it"
    time.sleep(0.4)
    return "" if said() == "files: 0" else f"got {said()}"

def export(dir, was):
    if not dialog("Export text", was): return "no dialog opened"
    key(ord("a"), CTRL); type_(f"{dir}/new"); key(ENTER)
    if not closed(was): return "Return did not close it"
    time.sleep(0.4)
    return "" if said() == f"save: {dir}/new.txt" else f"got {said()}"

def export_over(dir, was):
    if not dialog("Export text", was): return "no dialog opened"
    key(ord("a"), CTRL); type_(f"{dir}/c"); key(ENTER)
    time.sleep(1.5)
    if not (windows() - was): return f"c.txt is there, and it was not asked about: {said()}"
    # The one that comes back is another window. Left without the keyboard it
    # hears Escape only if it happens to be under the pointer.
    focus(windows() - was)
    key(ESC)
    # Its list of names that go on as typed, if open, takes the first Escape.
    time.sleep(0.5)
    if windows() - was: key(ESC)
    if not closed(was): return "Escape did not close it"
    time.sleep(0.4)
    return "" if said() == "save: cancelled" else f"got {said()}"

bad = 0
for case in (pictures, cancelled, export, export_over):
    dir = f"/tmp/aeui{os.getpid()}{case.__name__.replace('_', '')}"   # nothing in it that is typed with Shift
    os.mkdir(dir)
    for f in ("a.png", "B.JPG", "c.txt", "d.zip"): open(f"{dir}/{f}", "w").close()
    env = dict(os.environ, AETHER_UI_TEST_PORT=PORT, PROMPT_DEMO_FOLDER=dir,
               GDK_BACKEND="x11", GTK_USE_PORTAL="0", GDK_DEBUG="no-portals")
    env.pop("AETHER_UI_HEADLESS", None)
    app = subprocess.Popen([BIN], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(50):
            try: ask("/widgets"); break
            except OSError: time.sleep(0.1)
        time.sleep(0.6)
        why = case(dir, windows())
    except (OSError, IndexError) as e: why = f"{type(e).__name__}: {e}"
    if app.poll() is not None: why = f"the app died ({app.returncode}); {why}"
    print(f"  {'FAIL' if why else 'OK  '} real dialogs, {case.__name__}{': ' + why if why else ''}")
    bad |= bool(why)
    if why and os.environ.get("AEUI_SHOT"): subprocess.run(["import", "-window", "root", f"{os.environ['AEUI_SHOT']}-{case.__name__}.png"])
    app.kill(); app.wait()
    shutil.rmtree(dir)
sys.exit(1 if bad else 0)
