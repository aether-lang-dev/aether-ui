#!/usr/bin/env python3
"""What a screen reader on Linux gets of the things drawn on a canvas.

Run inside a session of its own, so that nobody's is touched:

    xvfb-run -a dbus-run-session -- python3 tests/semantics_demo/real_reader_atspi.py <semantics_demo>

It starts the app, turns assistive technology on as a desktop's settings do,
and goes about the app over the accessibility bus (AT-SPI), as Orca does:
nothing here asks the app's own driver.
"""
import os
import subprocess
import sys
import time

import gi
from gi.repository import Gio, GLib

A = "org.a11y.atspi."
PROPS = "org.freedesktop.DBus.Properties"
CHECKED, FOCUSED, SHOWING = 4, 12, 25
fails = 0


def check(ok, what, got=""):
    global fails
    print("    %s %s%s" % ("ok  " if ok else "FAIL", what, "" if ok else "   (%s)" % (got,)))
    fails += 0 if ok else 1


def spin(seconds):
    loop = GLib.MainLoop()
    GLib.timeout_add(int(seconds * 1000), loop.quit)
    loop.run()


class Thing:
    def __init__(self, bus, name, path):
        self.bus, self.name, self.path = bus, name, path

    def call(self, iface, method, args=None):
        return self.bus.call_sync(self.name, self.path, iface, method, args, None, 0, 3000, None).unpack()

    def prop(self, iface, name):
        return self.call(PROPS, "Get", GLib.Variant("(ss)", (A + iface, name)))[0]

    def title(self):
        return self.prop("Accessible", "Name")

    def about(self):
        return self.prop("Accessible", "Description")

    def role(self):
        return self.call(A + "Accessible", "GetRoleName")[0]

    def state(self, bit):
        lo, hi = self.call(A + "Accessible", "GetState")[0]
        return bool((lo | hi << 32) >> bit & 1)

    def kids(self):
        return [Thing(self.bus, n, p) for n, p in self.call(A + "Accessible", "GetChildren")[0]]

    def does(self):
        return [a[0] for a in self.call(A + "Action", "GetActions")[0]]

    def do(self, name):
        return self.call(A + "Action", "DoAction", GLib.Variant("(i)", (self.does().index(name),)))[0]

    def at(self):
        return self.call(A + "Component", "GetExtents", GLib.Variant("(u)", (1,)))[0]


def find(t, role, title, deep=0):
    if deep and t.role() == role and t.title() == title:
        return t
    for k in t.kids() if deep < 12 else []:
        hit = find(k, role, title, deep + 1)
        if hit:
            return hit
    return None


def gtk_minor(root, win):
    """The app's GTK, 4.N: from the accessibility bus."""
    for a in root.kids():
        if any(w.path == win.path and w.name == win.name for w in a.kids()):
            return int(a.prop("Application", "Version").split(".")[1])
    return 0


def main():
    session = Gio.bus_get_sync(Gio.BusType.SESSION)
    env = dict(os.environ, GTK_A11Y="atspi")
    env.pop("AETHER_UI_TEST_PORT", None)
    env.pop("AETHER_UI_HEADLESS", None)
    app = subprocess.Popen([sys.argv[1]], env=env)
    try:
        addr = session.call_sync("org.a11y.Bus", "/org/a11y/bus", "org.a11y.Bus", "GetAddress", None, None, 0, -1, None).unpack()[0]
        flags = Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION
        bus = Gio.DBusConnection.new_for_address_sync(addr, flags, None, None)
        root = Thing(bus, "org.a11y.atspi.Registry", "/org/a11y/atspi/accessible/root")
        win = None
        for _ in range(60):
            spin(0.2)
            win = next((w for a in root.kids() for w in a.kids() if w.title() == "Drawn, and said"), None)
            if win:
                break
        if not win:
            print("    FAIL the app is not on the accessibility bus")
            return 1
        spin(0.5)
        check(find(win, "checkbox", "Walk") is None and find(win, "check box", "Walk") is None,
              "with no assistive technology on, no work is done for it")
        session.call_sync("org.a11y.Bus", "/org/a11y/bus", PROPS, "Set",
                          GLib.Variant("(ssv)", ("org.a11y.Status", "IsEnabled", GLib.Variant("b", True))), None, 0, -1, None)
        spin(1.0)

        # at-spi calls it one or the other, by its version.
        box = "check box" if find(win, "check box", "Walk") else "checkbox"
        walk, write = find(win, box, "Walk"), find(win, box, "Write")
        check(walk is not None and write is not None, "turned on, the drawn checkboxes are there")
        if not walk or not write:
            return 1
        check(not walk.state(CHECKED) and write.state(CHECKED), "one not ticked, one ticked")
        x, y, w, h = walk.at()
        x2, y2, w2, h2 = write.at()
        check((w, h, x2 - x, y2 - y) == (200, 30, 0, 30), "each where it is drawn", (walk.at(), write.at()))
        check(walk.does() == ["drawn.press", "drawn.show"], "what can be done, the press first", walk.does())

        heard = []
        bus.signal_subscribe(None, A + "Event.Object", None, None, None, 0,
                             lambda c, who, path, i, n, a, *u: heard.append((path, n, a.unpack()[0], a.unpack()[1])), None)
        # Registering is what makes an app send: by the signature of this version.
        for sig, args in (("(sass)", ("object:", [], "")), ("(s)", ("object:",))):
            try:
                root.bus.call_sync("org.a11y.atspi.Registry", "/org/a11y/atspi/registry", "org.a11y.atspi.Registry",
                                   "RegisterEvent", GLib.Variant(sig, args), None, 0, 1000, None)
            except GLib.Error:
                pass
        walk.do("drawn.press")
        spin(0.6)
        check(walk.state(CHECKED), "pressed, it is ticked")
        check((walk.path, "StateChanged", "checked", 1) in heard, "and the reader is told", heard)
        check(find(win, "label", "Walk is done") is not None, "the message that came is there")

        slider = find(win, "slider", "Volume")
        check(slider is not None, "the slider")
        # Not before GTK 4.10, where the number is in the description.
        ranged = "org.a11y.atspi.Value" in slider.call(A + "Accessible", "GetInterfaces")[0]
        if ranged:
            check(slider.prop("Value", "CurrentValue") == 40.0 and slider.prop("Value", "MaximumValue") == 100.0, "its number")
            slider.call(PROPS, "Set", GLib.Variant("(ssv)", (A + "Value", "CurrentValue", GLib.Variant("d", 70.0))))
            spin(0.5)
            check(slider.prop("Value", "CurrentValue") == 70.0, "set from the reader", slider.prop("Value", "CurrentValue"))
        else:
            check(slider.about() == "40 %", "its number, in its description", slider.about())
        slider.do("drawn.increase")
        spin(0.5)
        now = slider.prop("Value", "CurrentValue") if ranged else slider.about()
        check(now in (80.0, "50 %"), "and stepped up", now)

        field = find(win, "entry", "Password") or find(win, "text", "Password") or find(win, "text box", "Password")
        check(field is not None, "the field")
        if field:
            check("hunter2" not in field.about() + field.title(), "its password is not given out")
            del heard[:]
            # (GTK answers no to Component.GrabFocus for any widget.)
            check(field.do("drawn.focus"), "gone to")
            spin(0.6)
            if ranged:
                check(field.state(FOCUSED), "it has the keys")
                told = (field.path, "StateChanged", "focused", 1) in heard
                if told or gtk_minor(root, win) >= 18:
                    check(told, "and the reader follows", heard)
                else:
                    print("         (GTK before 4.18 does not say so when that changes)")
            else:
                print("         (GTK before 4.10 cannot say which drawn thing has the keys)")
    finally:
        app.terminate()
        app.wait(5)
    print("  %s" % ("all passing" if not fails else "%d failing" % fails))
    return 1 if fails else 0


sys.exit(main())
