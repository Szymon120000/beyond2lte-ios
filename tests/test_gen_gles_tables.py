#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""AArch64 call decoding in scripts/gen-gles-tables.py.

iOS 26 signs many indirect calls, so QuartzCore reaches the GLI table through
`BLRAAZ Xn` (0xd63f081f | Rn << 5), not plain `BLR Xn` (0xd63f0000 | Rn << 5).
A table check that only knew the unsigned form read the table call as a
pointer-authentication trap and gave up with "no table call".
"""
from pathlib import Path
import importlib.util
ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('gen', ROOT / 'scripts/gen-gles-tables.py')
gen = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gen)

# BL to a fixed target.
assert gen.is_call(0x940005b5)
assert gen.bl_target(0x1000, 0x940005b5) == 0x1000 + 0x16d4

# Unsigned indirect branches and calls, with the target register in bits 9-5.
for register in (0, 8, 17):
    for base in (0xd61f0000, 0xd63f0000):          # BR, BLR
        assert gen.is_call(base | (register << 5))
    for base in (0xd61f081f, 0xd61f0c1f,           # BRAAZ, BRABZ
                 0xd63f081f, 0xd63f0c1f):          # BLRAAZ, BLRABZ
        assert gen.is_call(base | (register << 5))

# Signed branches that name the modifier register in bits 20-16.
for base in (0xd71f081f, 0xd71f0c1f,               # BRAA, BRAB
             0xd73f081f, 0xd73f0c1f):              # BLRAA, BLRAB
    for register in (0, 8, 17):
        assert gen.is_call(base | (register << 5) | (3 << 16))

# The real iOS 26 call site: BLRAAZ X8.
assert gen.is_call(0xd63f091f)

# Things that are not calls must stay out: RET, ERET, NOP, a load/store pair.
for word in (0xd65f03c0, 0xd69f03e0, 0xd503201f, 0xa90157f6, 0xf941da88):
    assert not gen.is_call(word)

# The prepared root runs precompiled text (docs/arm64e-precompile.md), so the
# profile records both the cache's entry words and the form b2l_nc_native
# writes; the hook accepts either. All three wrapped functions start PACIBSP.
assert gen.device_word(0xd503237f) == 0xd503201f   # PACIBSP -> NOP
assert gen.device_word(0xd503233f) == 0xd503201f   # PACIASP -> NOP
assert gen.device_word(0xd65f0bff) == 0xd65f03c0   # RETAA -> RET
assert gen.device_word(0xd63f081f) == 0xd63f0000   # BLRAAZ x0 -> BLR x0
assert gen.device_word(0xd10103ff) == 0xd10103ff   # SUB SP, unchanged
assert gen.device_word(0xa90157f6) == 0xa90157f6   # STP, unchanged

print('gen-gles-tables call decoding tests passed')
