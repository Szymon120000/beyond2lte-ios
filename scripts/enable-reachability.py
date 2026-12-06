#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Seed iOS Reachability (one-hand mode) into the MobileGestalt cache.

SpringBoard only installs its bottom-edge Reachability gesture when
MobileGestalt answers true for UIReachability.  The port regenerates the
MobileGestalt cache from the device tree; the regenerated 38-entry cache has
no UIReachability answer, so the capability is missing and neither the
Settings toggle nor the gesture appears.

This tool reads the HFS+ userdata volume raw from TWRP, finds
com.apple.MobileGestalt.plist through the catalog B-tree, and adds the
UIReachability answer to CacheExtra.  The plist is padded back to its exact
original length, so the catalog and every other on-disk structure stay
untouched.

**The answer does not survive a boot.**  Native MobileGestalt rewrote the
cache during the next boot after the 2026-12-06 verified write and removed
the key again (docs/reachability.md).  Use this as a same-boot probe until a
fix above the cache exists.

Dry run by default.  --write performs the one-block write and verifies it by
reading the file back.  A full copy of the original allocation is kept next
to the receipt so --restore can put it back.

  python3 scripts/enable-reachability.py --serial R58M414W7EV
  python3 scripts/enable-reachability.py --serial R58M414W7EV --write
  python3 scripts/enable-reachability.py --serial R58M414W7EV \
      --restore out/reachability-R58M414W7EV.json
"""
import argparse
import hashlib
import json
import plistlib
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REACHABILITY_KEY = "m4UsCAgXhbdnwLebiyKMiw"  # libMobileGestalt UIReachability
PAD_KEY = "b2l-padding"
CACHE_NAME = "com.apple.MobileGestalt.plist"
BLOCK = 4096
VOLUME_HEADER_OFFSET = 1024


def die(message):
    sys.exit(f"error: {message}")


class Device:
    def __init__(self, serial, adb):
        self.serial = serial
        self.adb = [adb, "-s", serial]

    def run(self, args, binary=False, timeout=300):
        command = self.adb + args
        return subprocess.run(
            command, check=True, timeout=timeout,
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            text=not binary)

    def shell(self, command, timeout=300):
        return subprocess.check_output(
            self.adb + ["shell", command], text=True,
            stderr=subprocess.DEVNULL, timeout=timeout).strip()

    def state(self):
        result = subprocess.run(
            self.adb + ["get-state"], capture_output=True, text=True,
            timeout=30)
        return result.stdout.strip() if result.returncode == 0 else "absent"

    def read_blocks(self, block, count):
        out = self.run(
            ["exec-out", f"dd if={self.userdata} bs={BLOCK} "
                         f"skip={block} count={count} 2>/dev/null"],
            binary=True, timeout=600).stdout
        want = block_size_bytes(count)
        if len(out) != want:
            die(f"short read at block {block}: {len(out)} of {want} bytes")
        return out

    def write_blocks(self, block, data):
        with tempfile.NamedTemporaryFile(prefix="b2l-reach-", delete=False) as f:
            f.write(data)
            temporary = f.name
        try:
            remote = "/tmp/b2l-reachability.bin"
            subprocess.run(self.adb + ["push", temporary, remote],
                           check=True, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=600)
            count = len(data) // BLOCK
            self.shell(f"dd if={remote} of={self.userdata} bs={BLOCK} "
                       f"seek={block} count={count} conv=fsync 2>/dev/null; sync",
                       timeout=600)
        finally:
            Path(temporary).unlink(missing_ok=True)


def block_size_bytes(count):
    return count * BLOCK


def parse_fork(data, offset):
    logical, clump, total = struct.unpack(">QII", data[offset:offset + 16])
    extents = []
    for index in range(8):
        start, count = struct.unpack(
            ">II", data[offset + 16 + index * 8:offset + 24 + index * 8])
        if count:
            extents.append((start, count))
    return logical, total, extents


def volume_layout(header):
    if len(header) < VOLUME_HEADER_OFFSET + 512:
        die("volume header is short")
    vh = header[VOLUME_HEADER_OFFSET:VOLUME_HEADER_OFFSET + 512]
    signature, version = struct.unpack(">HH", vh[:4])
    if signature != 0x4858 or version != 5:
        die(f"unsupported HFS+ signature {signature:#x} version {version}")
    block_size, total = struct.unpack(">II", vh[40:48])
    if block_size != BLOCK:
        die(f"unexpected HFS+ block size {block_size}")
    forks = {}
    for index, name in enumerate(("allocation", "extents", "catalog",
                                  "attributes", "startup")):
        forks[name] = parse_fork(vh, 112 + index * 80)
    return total, forks


def read_catalog(device, fork):
    logical, blocks, extents = fork
    if not logical or not blocks or not extents:
        die("catalog fork is incomplete")
    if sum(count for _, count in extents) != blocks:
        die("catalog extents do not cover the fork")
    chunks = []
    for start, count in extents:
        chunks.append(device.read_blocks(start, count))
    data = b"".join(chunks)
    if len(data) < logical:
        die("catalog is shorter than its logical size")
    return data[:logical]


def find_cache_record(catalog, name=CACHE_NAME):
    needle = name.encode("utf-16-be")
    position = 0
    found = []
    while True:
        hit = catalog.find(needle, position)
        if hit < 0:
            break
        position = hit + 1
        key_start = hit - 8
        if key_start < 0:
            continue
        key_length, = struct.unpack(">H", catalog[key_start:key_start + 2])
        name_length, = struct.unpack(">H", catalog[key_start + 6:key_start + 8])
        if key_length != 6 + 2 * len(name) or name_length != len(name):
            continue
        record = key_start + 2 + key_length
        if record & 1:
            record += 1
        record_type, = struct.unpack(">H", catalog[record:record + 2])
        if record_type != 2:  # HFSPlusCatalogFile
            continue
        file_id, = struct.unpack(">I", catalog[record + 8:record + 12])
        logical, blocks, extents = parse_fork(catalog, record + 88)
        if logical and extents:
            found.append({"file_id": file_id, "logical": logical,
                          "blocks": blocks, "extents": extents,
                          "record_offset": record})
    if not found:
        die(f"no file record for {name} in the catalog")
    # The first regular file record is the shared cache; thread records are
    # skipped above because their type is not 2.
    return found[0]


def read_file(device, record):
    chunks = []
    for start, count in record["extents"]:
        chunks.append(device.read_blocks(start, count))
    data = b"".join(chunks)
    if len(data) < record["logical"]:
        die("file extents are shorter than the logical size")
    return data[:record["logical"]], data


def write_file(device, record, allocation, content):
    if len(content) != record["logical"]:
        die("patched file changed length")
    if len(allocation) != sum(count for _, count in record["extents"]) * BLOCK:
        die("allocation size mismatch")
    patched = bytearray(allocation)
    patched[:len(content)] = content
    offset = 0
    for start, count in record["extents"]:
        size = block_size_bytes(count)
        device.write_blocks(start, bytes(patched[offset:offset + size]))
        offset += size


def add_key(content):
    cache = plistlib.loads(content)
    extra = cache.get("CacheExtra")
    if not isinstance(extra, dict):
        die("cache has no CacheExtra dictionary")
    if extra.get(REACHABILITY_KEY) is True:
        return content, "already enabled"
    if REACHABILITY_KEY in extra and extra[REACHABILITY_KEY]:
        return content, "already enabled"
    extra[REACHABILITY_KEY] = True
    target = len(content)
    for padding in range(0, target + 1):
        extra[PAD_KEY] = "A" * padding
        candidate = plistlib.dumps(cache, fmt=plistlib.FMT_BINARY,
                                   sort_keys=False)
        if len(candidate) == target:
            return candidate, "patched"
        if len(candidate) > target:
            break
    die("the patched cache does not fit back into its own length; "
        "refusing to touch the catalog")


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def restore(device, receipt_path):
    receipt = json.loads(Path(receipt_path).read_text())
    backup = Path(receipt["backup"])
    allocation = backup.read_bytes()
    expected = sum(count for _, count in receipt["extents"]) * BLOCK
    if len(allocation) != expected:
        die("backup length does not match the receipt")
    offset = 0
    for start, count in receipt["extents"]:
        size = block_size_bytes(count)
        device.write_blocks(start, allocation[offset:offset + size])
        offset += size
    print(f"restored {receipt['name']} on {device.serial} from {backup}")


def main():
    parser = argparse.ArgumentParser(
        description="Add the UIReachability answer to the iOS MobileGestalt "
                    "cache through TWRP. Dry run unless --write is given.")
    parser.add_argument("--serial", required=True,
                        help="adb serial of the phone, e.g. R58M414W7EV")
    parser.add_argument("--adb", default="adb", help="adb executable")
    parser.add_argument("--userdata", default="/dev/block/by-name/userdata",
                        help="userdata block device or symlink")
    parser.add_argument("--write", action="store_true",
                        help="perform the verified write")
    parser.add_argument("--restore", metavar="RECEIPT",
                        help="restore the original allocation from a receipt")
    parser.add_argument("--output", default="out",
                        help="directory for the backup and receipt")
    args = parser.parse_args()

    if not all(character.isalnum() or character in "._-" for character in args.serial):
        die("serial must be a plain adb serial")

    device = Device(args.serial, args.adb)
    device.userdata = args.userdata
    if device.state() != "recovery":
        die("phone must be in TWRP recovery")
    if device.shell("id -u") != "0":
        die("TWRP shell must be root")
    if device.shell("getprop ro.product.device") != "beyond2lte":
        die("unexpected device")

    if args.restore:
        restore(device, args.restore)
        return

    header = device.read_blocks(0, 1)
    total_blocks, forks = volume_layout(header)
    print(f"{args.serial}: userdata {total_blocks} x {BLOCK} bytes, "
          f"catalog {forks['catalog'][0]} bytes")
    catalog = read_catalog(device, forks["catalog"])
    record = find_cache_record(catalog)
    print(f"{CACHE_NAME}: file {record['file_id']}, "
          f"{record['logical']} bytes in {record['blocks']} blocks, "
          f"extents {record['extents']}")
    content, allocation = read_file(device, record)
    patched, status = add_key(content)
    print(f"reachability key: {status}")
    if status == "patched":
        print(f"  {sha256(content)[:16]} -> {sha256(patched)[:16]}")
    if not args.write:
        print("dry run: add --write to store the patched cache")
        return
    if status == "already enabled":
        return

    out = Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    backup = out / f"reachability-{args.serial}-{stamp}.bin"
    backup.write_bytes(allocation)
    receipt_path = out / f"reachability-{args.serial}-{stamp}.json"
    receipt = {
        "serial": args.serial,
        "device": args.userdata,
        "name": CACHE_NAME,
        "logical": record["logical"],
        "blocks": record["blocks"],
        "extents": record["extents"],
        "original_sha256": sha256(content),
        "patched_sha256": sha256(patched),
        "backup": str(backup),
    }
    receipt_path.write_text(json.dumps(receipt, indent=2) + "\n")

    write_file(device, record, allocation, patched)
    verified, _ = read_file(device, record)
    if verified != patched:
        die("readback does not match the patched cache")
    print(f"verified: {sha256(verified)} is stored")
    print(f"backup: {backup}")
    print(f"receipt: {receipt_path}")
    print("warning: native MobileGestalt rewrote this cache at the next boot on "
          "2026-12-06 (docs/reachability.md); treat this as a same-boot probe, "
          "not a persistent enable")


if __name__ == "__main__":
    main()
