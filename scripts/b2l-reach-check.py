#!/usr/bin/env python3
"""Read a Reachability verification run and say whether it passed.

The plan photographs Accessibility > Touch (where the row only exists when
`allowOnAllDevices` is in the PrototypeTools archive) and then pulls down from
the bottom edge twice (where an enabled Reachability shifts the page down).
Screenshots alone make that verdict easy to miss by eye, so this reads the
shot names out of `results.json`, OCRs the Touch page and measures how much
the pull changed the frame.

    python3 scripts/b2l-reach-check.py out/logs/reach-verify-RUN

Exit status: 0 pass, 1 row missing, 2 row present but no shift, 3 incomplete.
"""
import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageChops, ImageStat


def shots(directory):
    """Map the plan's shot names to files, from the NN-name.png convention."""
    results = directory / 'results.json'
    if not results.exists():
        return {}
    data = json.loads(results.read_text())
    found = {}
    for shot in data.get('shots', []):
        name = Path(shot['file']).stem
        name = name.split('-', 1)[1] if '-' in name else name
        found[name] = directory / shot['file']
    return found


def ocr(path):
    if shutil.which('tesseract') is None:
        return None
    try:
        out = subprocess.run(['tesseract', str(path), 'stdout', '--psm', '6'],
                             capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return None
    return out.stdout.lower() if out.returncode == 0 else None


def changed_fraction(before, after, width=360, threshold=24):
    """Fraction of pixels that differ by more than `threshold` after scaling."""
    a = Image.open(before).convert('L')
    b = Image.open(after).convert('L')
    if a.size != b.size:
        return 1.0, 255.0
    height = max(1, round(a.height * width / a.width))
    a = a.resize((width, height))
    b = b.resize((width, height))
    diff = ImageChops.difference(a, b)
    mean = ImageStat.Stat(diff).mean[0]
    changed = sum(1 for value in diff.getdata() if value > threshold)
    return changed / float(width * height), mean


def lit_fraction(path, threshold=16):
    """Share of pixels brighter than the black wallpaper and the top off-screen area.

    A Reachability pull keeps the (white) settings page on screen, shifted
    down; a swipe that instead went home, or a compositor that lost the page,
    leaves a nearly black frame.  That distinction matters because both change
    plenty of pixels.
    """
    grey = Image.open(path).convert('L')
    histogram = grey.histogram()
    total = float(grey.width * grey.height)
    return sum(histogram[threshold:]) / total


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('directory', type=Path)
    args = parser.parse_args()
    if not args.directory.is_dir():
        sys.exit(f'no such run directory: {args.directory}')

    found = shots(args.directory)
    if not found:
        print(f'{args.directory.name}: incomplete: no results.json or shots')
        return 3

    touch = [name for name in found if name.startswith('touch')]
    text = {name: ocr(found[name]) for name in touch}
    row = any(t is not None and 'reachability' in t for t in text.values())
    on_page = any(t is not None and 'assistivetouch' in t for t in text.values())

    print(f'{args.directory.name}: touch shots {touch or "none"}')
    for name in touch:
        state = 'OCR unavailable' if text[name] is None else (
            'Reachability found' if 'reachability' in text[name] else 'no Reachability')
        print(f'  {name}: {state}')
    if touch and not on_page and all(t is not None for t in text.values()):
        print('  note: no AssistiveTouch text; the Touch page may not be open')

    pulls = []
    for before_name, pull_name in (('settings-before', 'reach-pull1'),
                                   ('after-dismiss', 'reach-pull2'),
                                   ('reach2-before', 'reach2-pull')):
        if before_name in found and pull_name in found:
            fraction, mean = changed_fraction(found[before_name], found[pull_name])
            lit = lit_fraction(found[pull_name])
            pulls.append((pull_name, fraction, mean, lit))
            print(f'  {pull_name} vs {before_name}: {fraction * 100:.1f}% pixels '
                  f'changed, mean {mean:.1f}/255, {lit * 100:.1f}% lit')

    shifted = any(fraction > 0.05 for _, fraction, _, _ in pulls)
    lost = any(lit < 0.10 for _, _, _, lit in pulls)
    if row and shifted and lost:
        print('PULL MOVED BUT THE PAGE IS GONE: the compositor lost the shifted '
              'settings page (black frame)')
        return 2
    if row and shifted:
        print('PASS: Reachability row is present and the bottom-edge pull moved the UI')
        return 0
    if row and not pulls:
        print('INCOMPLETE: row present, but this run has no pull comparison')
        return 3
    if row:
        print('ROW PRESENT BUT NO PULL SHIFT: the user toggle may be off')
        return 2
    if not touch:
        print('INCOMPLETE: no Touch-page screenshots')
        return 3
    if all(t is None for t in text.values()):
        print('INCOMPLETE: OCR unavailable, cannot decide about the row')
        return 3
    print('ROW MISSING: the archive was not read or was cleared')
    return 1


if __name__ == '__main__':
    sys.exit(main())
