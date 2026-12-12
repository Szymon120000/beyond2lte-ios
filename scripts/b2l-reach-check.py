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


def word_boxes(path):
    """Recognised words with their boxes: (word, left, top, width, height)."""
    tesseract = shutil.which('tesseract')
    if tesseract is None:
        return []
    try:
        out = subprocess.run([tesseract, str(path), 'stdout', '--psm', '6', 'tsv'],
                             capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return []
    if out.returncode != 0:
        return []
    boxes = []
    for line in out.stdout.splitlines()[1:]:
        fields = line.split('\t')
        if len(fields) < 12:
            continue
        word = fields[11].strip()
        if not word:
            continue
        try:
            left, top, width, height = (int(fields[i]) for i in (6, 7, 8, 9))
        except ValueError:
            continue
        boxes.append((word.lower(), left, top, width, height))
    return boxes


def switch_green_fraction(image, top, height):
    """Share of green pixels in the switch area beside a settings row.

    An enabled iOS switch has a green track; a disabled one has a grey track
    and a white knob.  That separates the two without reading the value text.
    """
    width, image_height = image.size
    centre = top + height // 2
    reach = max(45, height)
    x0, x1 = int(width * 0.72), int(width * 0.99)
    y0, y1 = max(0, centre - reach), min(image_height, centre + reach)
    data = image.crop((x0, y0, x1, y1)).convert('RGB').tobytes()
    green = 0
    for i in range(0, len(data), 3):
        r, g, b = data[i], data[i + 1], data[i + 2]
        if g > r + 25 and g > b + 25 and g > 90:
            green += 1
    return green / max(1, len(data) // 3)


def row_switch(path):
    """'on', 'off' or 'unknown' for the switch beside the Reachability row."""
    boxes = [box for box in word_boxes(path) if box[0] == 'reachability']
    if not boxes:
        return 'unknown'
    # The row label is the tallest match; description text is smaller.
    _, _, top, _, height = max(boxes, key=lambda box: box[4])
    try:
        image = Image.open(path)
    except OSError:
        return 'unknown'
    fraction = switch_green_fraction(image, top, height)
    if fraction >= 0.04:
        return 'on'
    if fraction <= 0.015:
        return 'off'
    return 'unknown'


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


def top_lit_fraction(path, share=0.2, threshold=16):
    """Lit share of the top strip, where Reachability exposes the wallpaper.

    Moving the whole window down leaves the top ~40% of the screen empty.  A
    scroll, a keyboard or a page change keeps a lit navigation bar there, so
    this is what separates a real Reachability pull from a frame that merely
    changed.
    """
    grey = Image.open(path).convert('L')
    band = grey.crop((0, 0, grey.width, max(1, int(grey.height * share))))
    histogram = band.histogram()
    return sum(histogram[threshold:]) / float(band.width * band.height)


def pull_verdict(pulls):
    """Classify the measured pull frames.

    'shift' when one pull changed the frame, kept the page lit and left the
    top dark (Reachability).  'moved' when a changed frame kept the top lit
    (scroll, page change, keyboard).  'lost' only when every changed frame is
    nearly black: one good pull followed by a frame the display timed out on
    must still pass, which is why this cannot be a single global test.
    """
    moved = [pull for pull in pulls if pull[1] > 0.05]
    if any(lit > 0.10 and top < 0.10 for _, _, _, lit, top in moved):
        return 'shift'
    if moved and all(lit <= 0.10 for _, _, _, lit, _ in moved):
        return 'lost'
    if any(lit > 0.10 for _, _, _, lit, _ in moved):
        return 'moved'
    return None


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
    toggle = 'unknown'
    for name in touch:
        if text[name] is None:
            state = 'OCR unavailable'
        elif 'reachability' in text[name]:
            switch = row_switch(found[name])
            if switch == 'on' or (switch == 'off' and toggle == 'unknown'):
                toggle = switch
            state = f'Reachability found, switch {switch}'
        else:
            state = 'no Reachability'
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
            top = top_lit_fraction(found[pull_name])
            pulls.append((pull_name, fraction, mean, lit, top))
            print(f'  {pull_name} vs {before_name}: {fraction * 100:.1f}% pixels '
                  f'changed, mean {mean:.1f}/255, {lit * 100:.1f}% lit, '
                  f'top {top * 100:.1f}% lit')

    verdict = pull_verdict(pulls)
    if row and verdict == 'shift':
        print('PASS: Reachability row is present and the bottom-edge pull exposed '
              'the top of the screen')
        return 0
    if row and verdict == 'lost':
        print('PULL MOVED BUT THE PAGE IS GONE: the compositor lost the shifted '
              'settings page (black frame)')
        return 2
    if row and not pulls:
        print('INCOMPLETE: row present, but this run has no pull comparison')
        return 3
    if row and verdict == 'moved':
        print('PULL CHANGED THE PAGE WITHOUT EXPOSING THE TOP: that is a scroll '
              'or a page change, not Reachability')
        return 2
    if row:
        if toggle == 'off':
            print('ROW PRESENT BUT NO PULL SHIFT: the Reachability switch is OFF; '
                  'turn it on in Accessibility > Touch')
        elif toggle == 'on':
            print('ROW AND SWITCH PRESENT BUT NO PULL SHIFT: check the pull geometry')
        else:
            print('ROW PRESENT BUT NO PULL SHIFT: the switch state could not be read')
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
