# ASK: std.truetype should read CFF outlines (.otf)

**RESOLVED in Aether 0.1036.0** (#4236). Tried here on the branch before it was
merged; aether-ui's pins have not moved to it yet.

**To:** aether. **From:** aether-ui. **Date:** 2026-12-27.
**Severity:** AeVG's own renderer cannot use the face a Linux machine gives
for Courier, and for many another name, so text comes out in a stand-in.

## What happens

`truetype.load` refuses a font with CFF outlines, and says so. On an Arch
machine `fc-match` gives, all from the `gsfonts` package:

| asked for | given |
|---|---|
| courier | NimbusMonoPS-Regular.otf |
| Helvetica | NimbusSans-Regular.otf |

There is no TrueType twin of these on that machine. cairo, librsvg and
Firefox draw them; AeVG's own renderer falls back to Liberation Mono.

## Where it shows

An SVG that writes a letter in Courier with a white outline one unit wide and
no fill (so black, SVG's default). Courier's strokes are thinner than the
outline is wide and the letter is all white. A stand-in's are thicker, and a
black letter shows inside the white. On macOS, where Courier New is a .ttf,
the same renderer draws it as it should be.

## Wanted

`glyph_points` (or a sibling, since CFF's curves are cubic and
`GlyphPoints` says on or off a quadratic) and `outline` for a face whose
outlines are in `CFF `: Type 2 charstrings with their subroutines, and
CID-keyed fonts if they come cheaply. Hinting is not needed: hint operators
have only to be stepped over. `cmap`, `hmtx` and `name` are read already.

## Tried, 2026-12-27

Aether's branch `feat/truetype-cff-outlines` (8591008, on 0.1035.0) does this:
CFF curves come through `glyph_points` as quadratics, so nothing here had to
change to read them. With it, and with Courier, Helvetica and Times looked for
as Nimbus (`vg.text_face`), the drawing above scores 0.1 against librsvg on
Arch, where it scored 48. Not yet released; until then the stand-ins stay.
