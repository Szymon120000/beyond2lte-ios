#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Host tests for scripts/enable-reachability.py.

The device-facing parts need TWRP; the catalog record, fork and plist logic
are pure and are checked here against synthetic HFS+ structures.
"""
import importlib.util
import plistlib
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location(
    "enable_reachability", ROOT / "scripts" / "enable-reachability.py")
reach = importlib.util.module_from_spec(spec)
spec.loader.exec_module(reach)


def cache_plist(extra, target):
    """A binary cache padded to exactly target bytes with b2l-padding."""
    document = {"CacheUUID": "test", "CacheData": b"\0" * 32,
                "CacheVersion": "23G90", "CacheExtra": dict(extra)}
    for padding in range(0, target + 1):
        document["CacheExtra"][reach.PAD_KEY] = "A" * padding
        data = plistlib.dumps(document, fmt=plistlib.FMT_BINARY,
                              sort_keys=False)
        if len(data) == target:
            return data
        if len(data) > target:
            break
    raise AssertionError("target cannot be reached")


def test_add_key_preserves_length():
    original = cache_plist({}, 2048)
    patched, status = reach.add_key(original)
    assert status == "patched"
    assert len(patched) == len(original) == 2048
    cache = plistlib.loads(patched)
    assert cache["CacheExtra"][reach.REACHABILITY_KEY] is True
    assert reach.PAD_KEY in cache["CacheExtra"]


def test_add_key_is_idempotent():
    original = cache_plist({reach.REACHABILITY_KEY: True}, 2048)
    patched, status = reach.add_key(original)
    assert status == "already enabled"
    assert patched == original


def test_add_key_refuses_when_it_cannot_fit():
    # A dense cache with no free bytes: even the new key alone is longer than
    # the file, so add_key must refuse instead of growing the file.
    document = {"CacheUUID": "test", "CacheData": b"\0" * 32,
                "CacheVersion": "23G90",
                "CacheExtra": {f"key{index}": "x" * 40 for index in range(60)}}
    original = plistlib.dumps(document, fmt=plistlib.FMT_BINARY,
                              sort_keys=False)
    try:
        reach.add_key(original)
    except SystemExit as error:
        assert "refusing" in str(error)
    else:
        raise AssertionError("add_key accepted an impossible target")


def test_find_cache_record():
    name = reach.CACHE_NAME
    record_type = 2
    name_bytes = name.encode("utf-16-be")
    key = struct.pack(">HI", 6 + 2 * len(name), 4242) + \
        struct.pack(">H", len(name)) + name_bytes
    record = bytearray(88 + 80 + 80)
    struct.pack_into(">H", record, 0, record_type)
    struct.pack_into(">I", record, 8, 777)
    # dataFork: logical 8250, clump 0, total 3, extent (1234, 3)
    struct.pack_into(">QII", record, 88, 8250, 0, 3)
    struct.pack_into(">II", record, 88 + 16, 1234, 3)
    catalog = b"header" + key + bytes(record) + b"tail"

    found = reach.find_cache_record(catalog)
    assert found["file_id"] == 777
    assert found["logical"] == 8250
    assert found["blocks"] == 3
    assert found["extents"] == [(1234, 3)]


def test_volume_layout_and_fork():
    header = bytearray(4096)
    struct.pack_into(">HH", header, 1024, 0x4858, 5)
    struct.pack_into(">II", header, 1024 + 40, 4096, 8_388_608)
    catalog_offset = 1024 + 112 + 2 * 80
    struct.pack_into(">QII", header, catalog_offset, 154_140_672, 0, 37_632)
    struct.pack_into(">II", header, catalog_offset + 16, 240_386, 37_632)
    total, forks = reach.volume_layout(bytes(header))
    assert total == 8_388_608
    logical, blocks, extents = forks["catalog"]
    assert (logical, blocks, extents) == (154_140_672, 37_632,
                                          [(240_386, 37_632)])


def test_short_catalog_is_rejected():
    class Broken:
        def read_blocks(self, block, count):
            return b"\0" * (count * reach.BLOCK)

    try:
        reach.read_catalog(Broken(), (100, 2, [(1, 1)]))
    except SystemExit as error:
        assert "do not cover" in str(error)
    else:
        raise AssertionError("incomplete catalog was accepted")


def main():
    for name, function in sorted(globals().items()):
        if name.startswith("test_") and callable(function):
            function()
    print("reachability patch: plist padding, idempotence, refusal, "
          "catalog records, forks and short catalog PASS")


if __name__ == "__main__":
    main()
