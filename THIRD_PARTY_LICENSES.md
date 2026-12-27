# Third-party code in aether-ui

Code here that began as someone else's, with the licence it came under.

## font-zy

`deps/ae2d/ae2d/cover.ae` is a port to Aether of the rasteriser in font-zy's
`src/raster.zig` (the signed-area accumulation fill, which font-zy has from
font-rs), from https://github.com/Youssef-Afella/font-zy at 30d94e2.

    MIT License

    Copyright (c) 2026 Youssef Afella

    Permission is hereby granted, free of charge, to any person obtaining a copy
    of this software and associated documentation files (the "Software"), to deal
    in the Software without restriction, including without limitation the rights
    to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
    copies of the Software, and to permit persons to whom the Software is
    furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in all
    copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
    OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
    SOFTWARE.

## Trajan's Column

The drawing in `apps/trajans_column/trajans_column.ae` is an adaptation of
["Trajans-Column-lower-animated.svg"](https://commons.wikimedia.org/wiki/File:Trajans-Column-lower-animated.svg)
by Hk kng (Wikimedia Commons, 2009), licensed under
[CC BY-SA 3.0](https://creativecommons.org/licenses/by-sa/3.0/). That one file
is under CC BY-SA 3.0 too, not under aether-ui's own licence; what was changed is
in `apps/trajans_column/NOTICE`. It is an app of its own: the toolkit does not
use it.
