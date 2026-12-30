# vg, the part of it that needs a window

AeVG, the drawing language, is in the ae2d package: `deps/ae2d/vg/`, a git
submodule here, with [its README](../deps/ae2d/vg/README.md) and its tests. It
moved there so that an engine or a server can draw with it and not have a
toolkit. The two folders are one package to a program: `import vg` finds the
one there, `import vg.live` the one here, and an app changes nothing but its
build, which names both:

    --lib <aether-ui> --lib <aether-ui>/deps/ae2d

What is here:

- `live.ae`: a scene live in a window (`vg.live`), with its regions, its
  redraws and the real pointer and keyboard.
- `backend/canvas.ae`: vg drawn by the platform's own canvas (cairo,
  CoreGraphics, Direct2D, Android's). `backend/gtk.ae` is its old name.
- `chart/`: the Chartist port.
- `test/`: what is tested with the toolkit linked, and the scores against
  librsvg over the W3C's SVGs.

What vg asks of the program it is in (the width of the system's text, a font's
file, a picture's pixels) are the `vg_host_*` functions of
`deps/ae2d/vg/host.ae`; this toolkit's answers are in
`backend/aether_ui_system_extras.c`.

A module's name is in one of the two folders only. Something new that needs no
window goes there.
