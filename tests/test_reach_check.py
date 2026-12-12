#!/usr/bin/env python3
"""The Reachability run checker reads plan shot names and measures the shift.

No OCR here: the helpers are the part that can silently pass a frozen frame.
A shift must score high, an identical frame zero, and a mismatched size must
not be mistaken for a small difference.
"""
import importlib.util
import json
from pathlib import Path
import tempfile

from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('reach_check', ROOT / 'scripts/b2l-reach-check.py')
check = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check)

with tempfile.TemporaryDirectory() as tmp:
    out = Path(tmp)
    for name in ('00-touch-top.png', '01-settings-before.png', '02-reach-pull1.png'):
        Image.new('RGB', (1440, 2904), 'black').save(out / name)
    (out / 'results.json').write_text(json.dumps({'shots': [
        {'file': '00-touch-top.png'},
        {'file': '01-settings-before.png'},
        {'file': '02-reach-pull1.png'},
    ]}))
    found = check.shots(out)
    assert set(found) == {'touch-top', 'settings-before', 'reach-pull1'}, found

    # A real Reachability shift moves about half the page; a frozen frame
    # moves nothing.  Compare against a solid frame, not two copies of one.
    before = Image.new('RGB', (1440, 2904), 'black')
    after = Image.new('RGB', (1440, 2904), 'white')
    before.save(out / 'a.png')
    after.save(out / 'b.png')
    fraction, mean = check.changed_fraction(out / 'a.png', out / 'b.png')
    assert fraction == 1.0 and mean > 250, (fraction, mean)

    shifted = Image.new('RGB', (1440, 2904), 'black')
    shifted.paste(Image.new('RGB', (1440, 1452), 'white'), (0, 1452))
    shifted.save(out / 'c.png')
    fraction, _ = check.changed_fraction(out / 'a.png', out / 'c.png')
    assert 0.45 < fraction < 0.60, fraction

    fraction, mean = check.changed_fraction(out / 'a.png', out / 'a.png')
    assert fraction == 0.0 and mean == 0.0, (fraction, mean)

    Image.new('RGB', (720, 1452), 'black').save(out / 'd.png')
    fraction, _ = check.changed_fraction(out / 'a.png', out / 'd.png')
    assert fraction == 1.0, fraction

    # The pull verdict must also reject a black frame: a home-screen swipe can
    # change many pixels without keeping the settings page on screen.
    assert check.lit_fraction(out / 'a.png') == 0.0
    assert check.lit_fraction(out / 'b.png') == 1.0
    assert 0.45 < check.lit_fraction(out / 'c.png') < 0.60

print('Reachability checker: shot names, shift fraction, lit frame and frozen frames PASS')
