#!/usr/bin/env python3
"""The run summary names the GPU path that actually ran.

GLES deliberately stands the translator down, so a log with GLES hooks and
frames is a GPU run even though it has no `GPU UI: hook: installed` line.
This locks in that distinction: a GLES-only run must not repeat the old
"translator NOT RUNNING" warning that hid successful GPU frames.
"""
import contextlib
import importlib.util
import io
from pathlib import Path
import tempfile

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('b2l_device', ROOT / 'scripts/b2l-device.py')
device = importlib.util.module_from_spec(spec)
spec.loader.exec_module(device)

CASES = [
    ('translator',
     'B2L GPU: self test passed\n'
     'B2L GPU UI: library running in pid 61\n'
     'B2L GPU UI: hook: installed at 0x1908a5e88, protect=0\n',
     'bootarg b2l_gles=0',
     'self-test passed, translator', False),
    ('gles',
     'B2L GPU: self test passed\n'
     'B2L GPU UI: library running in pid 61\n'
     'B2L GLES: hook: installed, QuartzCore slide 0x1997c000\n'
     'B2L GLES: eagl: frame 560 fbo 45\n'
     'B2L GLES: eagl: probe frame 560 fbo 45\n'
     'B2L GLES: eagl: frame 580 fbo 45\n',
     'bootarg b2l_gles=1',
     'self-test passed, GLES (3 frames)', False),
    ('neither',
     'B2L GPU: self test passed\n'
     'B2L GPU UI: library running in pid 61\n',
     'bootarg b2l_gles=1',
     'self-test passed, NOT RUNNING', True),
    ('cpu-only',
     'B2L GPU: self test passed\n',
     'bootarg b2l_gpu_ui=0',
     'self-test passed, NOT RUNNING (CPU-only plan)', False),
]

with tempfile.TemporaryDirectory() as tmp:
    kernel = Path(tmp) / 'kernel.txt'
    for name, text, plan, expected, warns in CASES:
        kernel.write_text(text)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            device.gpu_check(kernel, plan)
        report = out.getvalue()
        assert expected in report, (name, report)
        assert ('WARNING' in report) == warns, (name, report)

print('GPU run check: translator, GLES, neither and CPU-only plans PASS')
