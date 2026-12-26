# W3C SVG 1.1 (Second Edition) tests

**These files are W3C's, under W3C's licences, not this repository's MIT:
see [LICENSE.md](LICENSE.md). They are test data. Nothing here is built into
the toolkit, and the tests must not be edited.**

They are unmodified copies from the official archive of the test suite of 16
August 2011, <https://www.w3.org/Graphics/SVG/Test/20110816/>
(`W3C_SVG_11_TestSuite.tar.gz`, sha256
`b5f46cca1ad79b670f9179770b2366c57efd5c671d084144090feab4b7ff1030`).

228 of its 525 tests: the chapters `color`, `coords`, `masking`, `painting`,
`paths`, `pservers` (gradients and patterns), `render`, `shapes`, `struct`
(nested groups, `use`, `symbol`, `image`) and `styling` (CSS), each in `svg/`,
and in `images/` the pictures they refer to.

Left out:

- the other chapters: animation, scripting and interaction, linking, filters,
  text and fonts;
- 34 tests of these chapters that need a script to run;
- `resources/`, the suite's SVG fonts, which are GNU FreeFont (GPL). Tests
  name them, so their labels are drawn in a font of the machine's.

vg does not pass all of them. `vg/test/svg-score-pixels.py` draws each with
vg's own rasteriser and with librsvg and holds each to its score in
`vg/test/svg-scores-pixels.csv`, so a change cannot make one worse unseen; a
high score there is a gap, not a pass. To look at them side by side, as the
toolkit's canvas draws them:

    AEVG_SIZE=400 python3 vg/test/svg-compare-aevg.py
