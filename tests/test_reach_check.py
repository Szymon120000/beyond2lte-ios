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

    # Reachability moves the whole window down, so the top strip goes dark.  A
    # scroll or a keyboard keeps the navigation bar lit and must not pass.
    assert check.top_lit_fraction(out / 'a.png') == 0.0
    assert check.top_lit_fraction(out / 'b.png') == 1.0
    assert check.top_lit_fraction(out / 'c.png') == 0.0

    # The switch state comes from the track colour beside the row label, not
    # from the value text: green is on, grey is off.
    row = (461, 39)
    page = Image.new('RGB', (1440, 2904), 'white')
    off = page.copy()
    off.paste(Image.new('RGB', (146, 80), (197, 197, 199)), (1156, 440))
    assert check.switch_green_fraction(off, *row) <= 0.015
    on = page.copy()
    on.paste(Image.new('RGB', (146, 80), (52, 199, 89)), (1156, 440))
    assert check.switch_green_fraction(on, *row) >= 0.04
    # A grey row elsewhere on the page must not leak into the row band.
    assert check.switch_green_fraction(page, *row) == 0.0

    # One good pull followed by a frame the display timed out on is a pass,
    # not a lost page; the verdict is per changed frame.
    good = ('reach-pull1', 0.55, 120.0, 0.60, 0.02)
    black = ('reach-pull2', 0.90, 240.0, 0.00, 0.00)
    scroll = ('reach2-pull', 0.35, 30.0, 0.55, 0.40)
    frozen = ('reach2-pull', 0.00, 0.0, 0.50, 0.50)
    assert check.pull_verdict([good]) == 'shift'
    assert check.pull_verdict([good, black]) == 'shift'
    assert check.pull_verdict([scroll]) == 'moved'
    assert check.pull_verdict([scroll, black]) == 'moved'
    assert check.pull_verdict([black]) == 'lost'
    assert check.pull_verdict([frozen]) is None
    assert check.pull_verdict([]) is None

print('Reachability checker: shot names, shift, lit frame, dark top and switch PASS')
