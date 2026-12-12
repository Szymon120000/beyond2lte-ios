#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Drive the beyond2lte test cycle through TWRP's ADB, with no one at the phone.

  status                      identity, BOOT contents and run control
  backup OUT                  copy the whole BOOT partition to OUT
  flash IMAGE                 write a packaged boot.img to BOOT, verify readback
  run-control --wdt S --run S [--wdt-test]
                              rewrite only the 16 run-control bytes in BOOT
  boot [--wait S]             reboot from TWRP into XNU, wait for TWRP to return
  logs OUT                    pull and decode the persistent kernel log
  cycle IMAGE --run S         flash (if different), run control, boot, wait, logs
  plan FILE                   load a test plan (common/test/b2l_plan.h) for the next boot
  results OUT                 fetch plan results and screenshots (PNG) into OUT
  shots OUT                   fetch the Volume Down captures (PNG) into OUT
  test FILE --output OUT [--image IMAGE] [--run S]
                              flash (optional), plan, boot, wait, results and logs

Writes go only to the BOOT partition and the USERDATA capture region (raw
space 1 GiB past the end of the HFS volume, never inside it), after the device is confirmed to be the
expected rooted beyond2lte recovery. The return to TWRP relies on the run limit,
the hardware watchdog (armed by the loader from BOOT run control) or, failing
both, someone holding the buttons; `boot` reports which it was from the log.
"""
import argparse, hashlib, importlib.util, json, os, re, shlex, struct, subprocess, sys, tempfile, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERIAL = os.environ.get("B2L_SERIAL")   # the phone's adb serial; --serial overrides it
BOOT_BYTES = 57671680
PAGE = 2048
REMOTE = "/tmp/b2l-boot.img"

spec = importlib.util.spec_from_file_location("package_boot", ROOT / "scripts/package-boot.py")
pack = importlib.util.module_from_spec(spec); spec.loader.exec_module(pack)


class Device:
    def __init__(self, serial, adb):
        self.serial = serial
        self.adb = [adb, "-s", serial]

    def run(self, *args, timeout=600, **kw):
        return subprocess.run(self.adb + list(args), check=True, timeout=timeout, **kw)

    def shell(self, command, timeout=600):
        return subprocess.check_output(self.adb + ["shell", "-T", command], text=True, timeout=timeout).strip()

    def read(self, command, timeout=600):
        return subprocess.check_output(self.adb + ["exec-out", "sh", "-c", command], timeout=timeout)

    def state(self):
        r = subprocess.run(self.adb + ["get-state"], capture_output=True, text=True, timeout=30)
        return r.stdout.strip() if r.returncode == 0 else "absent"

    def require_recovery(self):
        if self.state() != "recovery":
            sys.exit("device must be in recovery (TWRP)")
        if self.shell("getprop ro.product.device") != "beyond2lte" or self.shell("id -u") != "0":
            sys.exit("expected rooted beyond2lte recovery")
        dev = self.shell("readlink -f /dev/block/by-name/boot")
        if not re.fullmatch(r"/dev/block/sd[a-z][0-9]+", dev):
            sys.exit(f"unexpected BOOT block path {dev!r}")
        size = int(self.shell("blockdev --getsize64 " + shlex.quote(dev)))
        if size != BOOT_BYTES:
            sys.exit(f"BOOT is {size} bytes, expected {BOOT_BYTES}")
        return dev

    def sha256(self, dev, length):
        return self.shell(f"head -c {int(length)} {shlex.quote(dev)} | sha256sum").split()[0]


CAP_BYTES, CAP_GAP, ALIGN = 1 << 30, 1 << 30, 1 << 20
RES_OFF, RES_BYTES, PLAN_BYTES = 65536, 65536, 65536
MANUAL_OFF, MANUAL_BYTES, MANUAL_SLOTS = 512 << 20, 512 << 20, 20
MANUAL_SLOT_BYTES, MANUAL_DATA_OFF = 24 << 20, 65536
MANUAL_HDR_MAGIC, MANUAL_SLOT_MAGIC = b"B2LSHOTH", b"B2LSHOT1"


def capture_region(d):
    """USERDATA device and region offset, by the kernel's own rule (b2l_plan.h)."""
    dev = d.shell("readlink -f /dev/block/by-name/userdata")
    if not re.fullmatch(r"/dev/block/sd[a-z][0-9]+", dev):
        sys.exit(f"unexpected USERDATA block path {dev!r}")
    size = int(d.shell("blockdev --getsize64 " + shlex.quote(dev)))
    vh = d.read(f"dd if={shlex.quote(dev)} bs=1024 skip=1 count=1 2>/dev/null")
    if vh[:2] not in (b"H+", b"HX"):
        sys.exit("USERDATA does not hold the HFS root")
    hfs = struct.unpack_from(">I", vh, 40)[0] * struct.unpack_from(">I", vh, 44)[0]
    start = (hfs + CAP_GAP + ALIGN - 1) // ALIGN * ALIGN
    if start + CAP_BYTES > size:
        sys.exit("no room for the capture region after the HFS volume")
    return dev, start


def host_compiler():
    """The host C compiler for the plan check, never the cross toolchain.

    A theos or Android clang on PATH rejects host flags such as --eh-frame-hdr,
    so use a system compiler unless B2L_CC says otherwise.
    """
    wanted = os.environ.get("B2L_CC")
    if wanted:
        return wanted
    for candidate in ("/usr/bin/clang", "/usr/bin/gcc", "/usr/bin/cc"):
        if Path(candidate).exists():
            return candidate
    return "cc"


def check_plan(text):
    """Run the kernel's parser on the host before the phone ever sees the plan."""
    import ctypes
    lib = ROOT / "out/tests/libb2lplan.dylib"
    header = ROOT / "common/test/b2l_plan.h"
    if not lib.exists() or lib.stat().st_mtime < header.stat().st_mtime:
        lib.parent.mkdir(parents=True, exist_ok=True)
        src = lib.with_suffix(".c")
        src.write_text('#include "b2l_plan.h"\nstatic struct b2l_plan p;\n'
                       'unsigned check(const char *t, unsigned n, unsigned *count)'
                       '{unsigned l=b2l_plan_parse(t,n,&p);*count=p.count;return l;}\n')
        subprocess.run([host_compiler(), "-shared", "-O1", "-I", str(header.parent), str(src), "-o", str(lib)], check=True)
    f = ctypes.CDLL(str(lib)).check
    f.argtypes = [ctypes.c_char_p, ctypes.c_uint, ctypes.POINTER(ctypes.c_uint)]
    f.restype = ctypes.c_uint
    count = ctypes.c_uint()
    # ctypes passes a str as wchar_t*, which the C parser reads as a NUL after
    # the first byte; the plan is UTF-8 bytes like the kernel sees them.
    raw = text if isinstance(text, bytes) else text.encode("utf-8")
    line = f(raw, len(raw), ctypes.byref(count))
    if line:
        sys.exit(f"plan rejected at line {line}")
    return count.value


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def trailer_of(prefix):
    if prefix[:8] != b"ANDROID!":
        raise ValueError("BOOT does not start with an Android header")
    kernel = struct.unpack_from("<I", prefix, 8)[0]
    trailer = PAGE + (kernel + PAGE - 1) // PAGE * PAGE
    if prefix[trailer:trailer + 8] != pack.MAGIC:
        raise ValueError("BOOT has no B2LXNU02 trailer")
    return trailer


def boot_info(d, dev):
    prefix = d.read(f"head -c 4800000 {shlex.quote(dev)}")
    trailer = trailer_of(prefix)
    size = struct.unpack_from("<Q", prefix, trailer + 16)[0]
    total = trailer + pack.HEADER_SIZE + size
    meta = prefix[trailer + 288:trailer + 320]
    return {"trailer_offset": trailer, "image_bytes": total,
            "run_control_offset": trailer + 304,
            "run_control": pack.check_run_control(meta[16:]),
            "image_sha256": d.sha256(dev, total)}


def known_build(sha):
    for manifest in sorted(ROOT.glob("out/0*/manifest.json")):
        if json.loads(manifest.read_text()).get("boot_sha256") == sha:
            return manifest.parent.name
    return None


def cmd_status(d, a):
    state = d.state()
    out = {"state": state}
    if state == "recovery":
        dev = d.require_recovery()
        info = boot_info(d, dev)
        info["build"] = known_build(info["image_sha256"])
        out.update(info)
    print(json.dumps(out, indent=2))


def cmd_backup(d, a):
    dev = d.require_recovery()
    out = Path(a.output)
    if out.exists():
        sys.exit("backup output exists; choose a new path")
    out.parent.mkdir(parents=True, exist_ok=True)
    data = d.read(f"dd if={shlex.quote(dev)} bs=1048576 2>/dev/null", timeout=900)
    if len(data) != BOOT_BYTES or sha256(data) != d.sha256(dev, BOOT_BYTES):
        sys.exit("BOOT backup read was short or changed")
    with out.open("xb") as f:
        f.write(data)
    print(json.dumps({"backup": str(out), "sha256": sha256(data)}))


def write_region(d, dev, data, offset, block):
    if offset % block or len(data) % block:
        raise ValueError("write must be block aligned")
    with tempfile.NamedTemporaryFile() as f:
        f.write(data); f.flush()
        d.run("push", f.name, REMOTE, capture_output=True)
    if d.shell(f"sha256sum {REMOTE}").split()[0] != sha256(data):
        sys.exit("pushed copy differs; nothing written")
    d.shell(f"dd if={REMOTE} of={shlex.quote(dev)} bs={block} seek={offset // block} conv=notrunc,fsync 2>&1 && sync && rm {REMOTE}")
    got = d.read(f"dd if={shlex.quote(dev)} bs={block} skip={offset // block} count={len(data) // block} 2>/dev/null")
    if got != data:
        sys.exit("READBACK MISMATCH after BOOT write; reflash a known image before rebooting")


def cmd_flash(d, a):
    image = Path(a.image).read_bytes()
    layout = pack.check_boot(Path(a.image))
    if len(image) > BOOT_BYTES:
        sys.exit("image larger than BOOT")
    dev = d.require_recovery()
    if d.sha256(dev, len(image)) == sha256(image):
        print(json.dumps({"flash": "already present", "sha256": sha256(image)}))
        return
    padded = image + bytes(-len(image) % 4096)
    write_region(d, dev, padded, 0, 4096)
    print(json.dumps({"flash": a.image, "sha256": sha256(image), "run_control": layout["run_control"],
                      "readback": "match"}))


def cmd_run_control(d, a):
    half = pack.run_control(a.wdt, a.run, pack.RUN_FLAG_WDT_TEST if a.wdt_test else 0)
    dev = d.require_recovery()
    info = boot_info(d, dev)
    write_region(d, dev, half, info["run_control_offset"], 16)
    print(json.dumps({"run_control": pack.check_run_control(half), "offset": info["run_control_offset"]}))


def wait_for(d, want, seconds):
    deadline = time.monotonic() + seconds
    seen = set()
    while time.monotonic() < deadline:
        s = d.state(); seen.add(s)
        if s == want:
            return True, seen
        time.sleep(5)
    return False, seen


def cmd_boot(d, a):
    d.require_recovery()
    started = time.monotonic()
    d.run("reboot", capture_output=True)
    gone, _ = wait_for(d, "absent", 60)
    back, seen = wait_for(d, "recovery", a.wait)
    took = round(time.monotonic() - started)
    if not back:
        sys.exit(f"TWRP did not return within {a.wait} s (states seen: {sorted(seen)}); "
                 "the phone needs Vol-Up+Power, or Vol-Down+Power in Upload mode")
    time.sleep(10)  # let TWRP mount and settle
    print(json.dumps({"returned_to_recovery_s": took, "left_recovery": gone}))


def cmd_logs(d, a):
    d.require_recovery()
    subprocess.run([sys.executable, str(ROOT / "scripts/pull-b2l-log.py"), "--serial", d.serial,
                    "--output", str(a.output), "--adb", d.adb[0]], check=True)
    summarize(Path(a.output))


def summarize(path):
    text = path.read_text(errors="replace").splitlines()
    keys = ("B2L WDT:", "B2L POWER:", "panic", "Darwin Kernel Version")
    hits = [l for l in text if any(k in l for k in keys)]
    for l in hits[-12:]:
        print("  " + l[:200])


def cmd_plan(d, a):
    text = Path(a.file).read_bytes()
    seq = int(time.time()) % 1000000000
    lines = text.decode().splitlines()
    body = "\n".join([f"B2LPLAN1 {seq}"] + [l for l in lines if not l.startswith("B2LPLAN1")]) + "\n"
    data = body.encode()
    if len(data) >= PLAN_BYTES:
        sys.exit("plan too long")
    steps = check_plan(data)
    d.require_recovery()
    dev, start = capture_region(d)
    write_region(d, dev, data + bytes(PLAN_BYTES - len(data)) + bytes(RES_BYTES), start, 4096)
    print(json.dumps({"plan": a.file, "seq": seq, "steps": steps, "region_offset": start}))


OPS = {1: "sleep", 2: "frames", 3: "settle", 4: "tap", 5: "hold", 6: "swipe", 7: "key", 8: "shot", 9: "restart"}


def cmd_results(d, a):
    from PIL import Image
    d.require_recovery()
    dev, start = capture_region(d)
    out = Path(a.output); out.mkdir(parents=True, exist_ok=True)
    raw = d.read(f"dd if={shlex.quote(dev)} bs=4096 skip={(start + RES_OFF) // 4096} count={RES_BYTES // 4096} 2>/dev/null")
    if raw[:8] != b"B2LRES01":
        sys.exit("no results in the capture region: the plan never started")
    version, seq, state, steps, shots, error_line, w, h, started, updated = struct.unpack_from("<10I", raw, 8)
    summary = {"seq": seq, "state": {1: "running (interrupted)", 2: "done", 3: "failed"}.get(state, state),
               "error_line": error_line, "display": [w, h], "started_ms": started, "updated_ms": updated,
               "steps": [], "shots": []}
    base = 256 + 60 * 64
    for i in range(steps):
        step, op, status, s0, s1, f0, f1, line = struct.unpack_from("<IIiIIIII", raw, base + 32 * i)
        summary["steps"].append({"step": step, "line": line, "op": OPS.get(op, op), "status": status,
                                 "ms": s1 - s0, "at_ms": s0, "frames": f1 - f0})
    for i in range(shots):
        off, nbytes, sw, sh, stride, fmt, t, step, frames = struct.unpack_from("<QIIIIIIII", raw, 256 + 64 * i)
        name = raw[256 + 64 * i + 40:256 + 64 * i + 56].split(b"\0")[0].decode()
        data = d.read(f"dd if={shlex.quote(dev)} bs=1048576 skip={(start + off) // ALIGN} count={(nbytes + ALIGN - 1) // ALIGN} 2>/dev/null",
                      timeout=300)[:nbytes]
        if len(data) != nbytes:
            sys.exit(f"short read of shot {name}")
        png = out / f"{i:02d}-{name}.png"
        Image.frombuffer("RGBA", (sw, sh), data, "raw", "BGRA", stride, 1).convert("RGB").save(png)
        summary["shots"].append({"file": png.name, "step": step, "at_ms": t, "frames": frames,
                                 "source": "surface" if fmt else "panel"})
    (out / "results.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps({k: summary[k] for k in ("seq", "state", "error_line")} |
                     {"steps": len(summary["steps"]), "shots": [s["file"] for s in summary["shots"]]}))
    bad = [s for s in summary["steps"] if s["status"]]
    for s in bad:
        print(f"  step {s['step']} (line {s['line']}, {s['op']}) status {s['status']}")


def cmd_shots(d, a):
    from PIL import Image
    d.require_recovery()
    dev, start = capture_region(d)
    out = Path(a.output); out.mkdir(parents=True, exist_ok=True)
    hdr = d.read(f"dd if={shlex.quote(dev)} bs=4096 skip={(start + MANUAL_OFF) // 4096} count=1 2>/dev/null")
    if hdr[:8] != MANUAL_HDR_MAGIC:
        sys.exit("no Volume Down captures: the manual ring has no header")
    version, count, head, dropped, w, h, stride, fmt, last_seq, last_t = struct.unpack_from("<10I", hdr, 8)
    summary = {"version": version, "count": count, "head": head, "dropped": dropped,
               "last_seq": last_seq, "shots": []}
    for slot in range(MANUAL_SLOTS):
        base = MANUAL_OFF + 65536 + slot * MANUAL_SLOT_BYTES
        rec = d.read(f"dd if={shlex.quote(dev)} bs=4096 skip={(start + base) // 4096} count=1 2>/dev/null")
        if rec[:8] != MANUAL_SLOT_MAGIC:
            continue
        seq, nbytes, sw, sh, sstride, sfmt, t = struct.unpack_from("<7I", rec, 8)
        if seq == 0 or seq > count or seq <= count - MANUAL_SLOTS or nbytes == 0:
            continue
        data = d.read(f"dd if={shlex.quote(dev)} bs=4096 skip={(start + base + MANUAL_DATA_OFF) // 4096} count={(nbytes + 4095) // 4096} 2>/dev/null",
                      timeout=300)[:nbytes]
        if len(data) != nbytes:
            sys.exit(f"short read of capture seq {seq}")
        png = out / f"{seq:04d}-{slot:02d}.png"
        Image.frombuffer("RGBA", (sw, sh), data, "raw", "BGRA", sstride, 1).convert("RGB").save(png)
        summary["shots"].append({"file": png.name, "seq": seq, "slot": slot, "at_ms": t,
                                 "width": sw, "height": sh, "source": "surface" if sfmt else "panel"})
    summary["shots"].sort(key=lambda s: s["seq"])
    (out / "shots.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps({"count": count, "dropped": dropped,
                      "shots": [s["file"] for s in summary["shots"]]}))


def cmd_test(d, a):
    out = Path(a.output)
    if a.image:
        a.image = str(a.image); cmd_flash(d, a)
    a.file = a.plan; cmd_plan(d, a)
    a.wdt, a.wdt_test = 60, False
    cmd_run_control(d, a)
    a.wait = a.run + 300
    cmd_boot(d, a)
    a.output = out; cmd_results(d, a)
    a.output = out / "kernel.txt"; cmd_logs(d, a)
    gpu_check(out / "kernel.txt", Path(a.file).read_text())


def gpu_check(kernel, plan):
    """A GPU comparison is void if neither the translator nor the GLES
    compositor ran (0157: the boot self-test failed and backboardd silently
    drew everything on the CPU).  In GLES mode the translator deliberately
    stands down, so only one hook line appears."""
    text = kernel.read_text(errors="replace")
    selftest = "self test passed" in text
    running = "GPU UI: library running in pid" in text
    translator = "GPU UI: hook: installed" in text
    gles_hook = "B2L GLES: hook: installed" in text
    gles_frames = len(re.findall(r"B2L GLES: eagl: (?:probe )?frame ", text))
    cpu_only = "b2l_gpu_ui=0" in plan
    paths = []
    if translator:
        paths.append("translator")
    if gles_hook or gles_frames:
        paths.append(f"GLES ({gles_frames} frames)")
    print(f"  GPU: self-test {'passed' if selftest else 'NOT PASSED'}, "
          f"{' + '.join(paths) if paths else 'NOT RUNNING'}"
          f"{' (CPU-only plan)' if cpu_only else ''}")
    if not cpu_only and not (selftest and running and (translator or gles_hook or gles_frames)):
        print("  WARNING: this run did not exercise the GPU path")


def cmd_cycle(d, a):
    cmd_flash(d, a)
    a.wdt_test = a.wdt_test
    cmd_run_control(d, a)
    cmd_boot(d, a)
    cmd_logs(d, a)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--serial", default=SERIAL, help="adb serial of the phone (default: $B2L_SERIAL)")
    p.add_argument("--adb", default="/opt/homebrew/bin/adb")
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("status")
    s = sub.add_parser("backup"); s.add_argument("output")
    s = sub.add_parser("flash"); s.add_argument("image")
    for name in ("run-control", "cycle"):
        s = sub.add_parser(name)
        if name == "cycle":
            s.add_argument("image"); s.add_argument("--output", required=True, type=Path)
            s.add_argument("--wait", type=int, default=0)
        s.add_argument("--wdt", type=int, default=60)
        s.add_argument("--run", type=int, default=0)
        s.add_argument("--wdt-test", action="store_true")
    s = sub.add_parser("boot"); s.add_argument("--wait", type=int, default=900)
    s = sub.add_parser("plan"); s.add_argument("file")
    s = sub.add_parser("results"); s.add_argument("output")
    s = sub.add_parser("shots"); s.add_argument("output")
    s = sub.add_parser("test"); s.add_argument("plan"); s.add_argument("--output", required=True)
    s.add_argument("--image"); s.add_argument("--run", type=int, default=900,
                   help="safety run limit; the plan's own restart normally comes first")
    s = sub.add_parser("logs"); s.add_argument("output", type=Path)
    a = p.parse_args()
    if a.cmd == "cycle":
        if not a.run:
            sys.exit("cycle needs --run so the phone comes back by itself")
        a.wait = a.wait or a.run + 300
    if not a.serial:
        sys.exit("name the phone: --serial SERIAL or B2L_SERIAL in the environment (see `adb devices`)")
    d = Device(a.serial, a.adb)
    {"status": cmd_status, "backup": cmd_backup, "flash": cmd_flash, "run-control": cmd_run_control,
     "boot": cmd_boot, "logs": cmd_logs, "cycle": cmd_cycle, "plan": cmd_plan,
     "results": cmd_results, "shots": cmd_shots, "test": cmd_test}[a.cmd](d, a)


if __name__ == "__main__":
    main()
