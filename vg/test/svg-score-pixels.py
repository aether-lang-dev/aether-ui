#!/usr/bin/env python3
"""svg-score-pixels.py: score vg's OWN rasteriser against librsvg.

svg-compare-aevg.py scores the toolkit's canvas (cairo on Linux). This one
scores vg.backend.pixels, the pure-Aether rasteriser that draws the same on
every OS: each SVG is drawn by build/svg_pixels (vg/test/svg_pixels.ae) and by
rsvg-convert at the same size, both over white, and the score is the mean
absolute difference of a channel, 0 the same to 255. Under 20 is good, under
40 ok, as the other harness has it.

  python3 vg/test/svg-score-pixels.py                 the vendored files, checked
                                                      against svg-scores-pixels.csv
  python3 vg/test/svg-score-pixels.py --update        write that file anew
  python3 vg/test/svg-score-pixels.py --svg-dir DIR --csv out.csv
                                                      another corpus, scored only

A check fails when a file scores more than --slack (1.0) worse than its line
in the csv, or stops drawing: a regression of the rasteriser or the loader. A
better score passes and says so; --update then keeps it. librsvg's own
drawing differs a little between its versions, which is what the slack is for.

Exit 0 pass, 1 fail, 77 skipped (no rsvg-convert or Pillow)."""
import argparse, csv, os, shutil, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
VENDORED = [ROOT / 'vg' / 'test' / 'w3c-svg11-testsuite' / 'svg', ROOT / 'vg' / 'test' / 'svg']
BASELINE = ROOT / 'vg' / 'test' / 'svg-scores-pixels.csv'


def build(out: Path) -> Path:
    """build/svg_pixels, by the same two steps ci.sh takes for vg's tests."""
    exe = out / 'svg_pixels'
    c = out / 'svg_pixels.c'
    subprocess.run(['aetherc', '--lib', str(ROOT), '--lib', str(ROOT / 'deps/ae2d'), str(ROOT / 'vg/test/svg_pixels.ae'), str(c)],
                   check=True, capture_output=True, cwd=ROOT)
    flags = subprocess.run(['ae', 'cflags'], check=True, capture_output=True, text=True).stdout.split()
    subprocess.run(['cc', '-w', '-O2', str(c), str(ROOT / 'deps/ae2d/vg/test/text_metrics_stub.c'), *flags, '-o', str(exe)],
                   check=True, capture_output=True, cwd=ROOT)
    return exe


def score(exe: Path, svg: Path, size: int, tmp: Path):
    """The file's score, or -1 when either side draws nothing."""
    from PIL import Image, ImageChops, ImageStat
    ours, ref = tmp / 'ours.ppm', tmp / 'ref.png'
    for p in (ours, ref):
        p.unlink(missing_ok=True)
    try:
        subprocess.run([str(exe), str(svg), str(ours), str(size)], check=True, capture_output=True, cwd=ROOT, timeout=120)
        subprocess.run(['rsvg-convert', '-w', str(size), '-h', str(size), '--keep-aspect-ratio', '-b', 'white',
                        '-o', str(ref), str(svg)], check=True, capture_output=True, timeout=120)
    except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
        return -1.0
    r = Image.open(ref).convert('RGB')
    o = Image.open(ours).convert('RGB')
    if o.size != r.size:
        o = o.resize(r.size)
    m = ImageStat.Stat(ImageChops.difference(r, o)).mean
    return float(sum(m) / len(m))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--svg-dir', type=Path, action='append')
    ap.add_argument('--csv', type=Path, default=BASELINE)
    ap.add_argument('--update', action='store_true')
    ap.add_argument('--size', type=int, default=400)
    ap.add_argument('--slack', type=float, default=1.0)
    a = ap.parse_args()
    try:
        import PIL  # noqa: F401
    except ImportError:
        print('  SKIP svg-score-pixels (needs Pillow)'); return 77
    if not shutil.which('rsvg-convert'):
        print('  SKIP svg-score-pixels (no rsvg-convert)'); return 77
    dirs = a.svg_dir or VENDORED
    scoring_only = bool(a.svg_dir) and a.csv == BASELINE
    files = sorted(f for d in dirs for f in d.glob('*.svg'))
    with tempfile.TemporaryDirectory() as t:
        tmp = Path(t)
        exe = build(tmp)
        def one(f):
            own = tmp / f.stem      # its two pictures, apart from its neighbours'
            own.mkdir()
            return f.name, score(exe, f, a.size, own)
        # A few at once: each is two programs run to their end.
        with ThreadPoolExecutor(min(4, os.cpu_count() or 1)) as pool:
            got = dict(pool.map(one, files))
    good = sum(1 for v in got.values() if 0 <= v < 20)
    ok = sum(1 for v in got.values() if 20 <= v < 40)
    none = sum(1 for v in got.values() if v < 0)
    drawn = [v for v in got.values() if v >= 0]
    mean = sum(drawn) / len(drawn) if drawn else 0.0
    line = f'{len(got)} files: {good} good, {ok} ok, {len(got) - good - ok - none} diff, {none} not drawn; mean {mean:.2f}'
    if a.update or scoring_only or a.csv != BASELINE:
        target = a.csv if not scoring_only else None
        if target:
            with open(target, 'w', newline='') as fh:
                w = csv.writer(fh, lineterminator='\n')
                w.writerow(['file', 'mae'])
                for n in sorted(got):
                    w.writerow([n, f'{got[n]:.1f}'])
        for n in sorted(got, key=lambda n: -got[n])[:10]:
            print(f'       {got[n]:6.1f}  {n}')
        print(f'  svg-score-pixels: {line}' + (f'; wrote {target}' if target else ''))
        return 0
    want = {r['file']: float(r['mae']) for r in csv.DictReader(open(a.csv))}
    bad, better = [], []
    for n, v in sorted(got.items()):
        if n not in want:
            bad.append(f'{n}: not in {a.csv.name} (run with --update)')
        elif v < 0 <= want[n]:
            bad.append(f'{n}: no longer drawn (was {want[n]:.1f})')
        elif want[n] < 0 <= v:
            better.append(f'{n}: {v:.1f}, was not drawn')
        elif v > want[n] + a.slack:
            bad.append(f'{n}: {v:.1f}, was {want[n]:.1f}')
        elif v < want[n] - a.slack:
            better.append(f'{n}: {v:.1f}, was {want[n]:.1f}')
    for b in better:
        print(f'       better  {b}')
    if bad:
        print(f'  FAIL svg-score-pixels: {line}')
        for b in bad:
            print(f'       {b}')
        return 1
    print(f'  OK   svg-score-pixels: {line}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
