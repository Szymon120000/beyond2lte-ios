# Unattended testing

Since builds [0149](build-0149.md)–[0153](build-0153.md), a BOOT image can be
flashed, booted, driven by injected touches and keys, photographed and
examined with nobody at the phone. Everything goes through TWRP's ADB.

## Pieces

| Piece | Where | What it does |
| --- | --- | --- |
| Run control | 16 bytes in the BOOT trailer | Watchdog timeout and run limit; rewritten in place |
| Hardware watchdog | Loader arms it, XNU feeds it | Panics and hangs reset into TWRP within 60 s |
| Capture region | 1 GiB of raw USERDATA, 1 GiB past the HFS volume | Test plan in; results and frames out |
| Test plan runner | `B2LTestPlan.cpp` | Runs the plan, injects input, saves frames |
| Device tool | `scripts/b2l-device.py` | Flash, plan, boot, wait, results, shots, logs |
| Comparison | `scripts/b2l-compare.py` | Pixel diffs between two runs, with artifact signatures |

## Running a plan

```sh
python3 scripts/b2l-device.py test tests/plans/tour.txt \
  --image out/0153/boot.img --run 900 --output out/logs/my-run
```

The phone is named by its adb serial: `B2L_SERIAL` in the environment or
`--serial` before the command. This flashes the image if it differs, then loads the plan with a fresh sequence
number. It sets a 900 s safety run limit and boots. Back in TWRP it fetches
`results.json`, the screenshots as PNG and the kernel log. A plan runs at most
once: if it crashes the phone, the next boot does not repeat it.

## Plan language

Plans are text, one step per line, `#` for comments. Coordinates are pixels
of the 1440x2904 presented display; times are in milliseconds. The format is
documented and parsed in `common/test/b2l_plan.h`; the host runs the same
parser before writing a plan to the phone.

| Step | Meaning |
| --- | --- |
| `frames N TIMEOUT` | Wait until N frames were presented since boot |
| `settle QUIET TIMEOUT` | Wait until no frame was presented for QUIET |
| `sleep MS` | Wait |
| `tap X Y`, `hold X Y MS` | Touch |
| `swipe X1 Y1 X2 Y2 MS` | Drag in 16 ms steps |
| `key power\|volup\|voldown\|home [MS]` | Button press |
| `shot NAME` | Save the frame being scanned out (lower case, at most 15 characters) |
| `trace NAME` | Log every failing syscall of processes named NAME, from boot |
| `bootarg KEY=NUMBER` | Append a boot argument read after the plan loads (e.g. `b2l_gpu_ui=0`) |
| `restart` | Restart into TWRP; every plan must end with it |

### Things learned writing plans

- **The display goes to sleep.** Touches on a dark screen are ignored, so press
  `key home` before the first touch.
- **iOS presents only when something changes.** A still lock screen produces no
  frames, so `frames 8 …` followed by a `sleep` is a better "booted" signal
  than a large frame count.
- **The unlock swipe must start at the very bottom edge** (`y=2903`). At
  `y=2895` the CPU path still unlocked, but the GPU path opened the
  notification history instead.
- **`settle` times out while a text cursor blinks.** The step records the
  timeout and the plan continues.

## Manual screenshots (Volume Down)

Holding Volume Down for 1.5 s saves the frame the display controller is
scanning out into a 20-slot ring in the capture region, independent of any
plan. A short press is still Volume Down; the hold also reaches iOS as Volume
Down, so the volume changes as usual. Holding both volume keys keeps its
existing meaning (3 s restarts into TWRP). Each slot holds one 1440x2904 BGRA
frame and the ring survives reboots; the 21st capture overwrites the oldest.

The ring starts at 512 MiB into the capture region, and plan shots stay below
that, so a plan and a manual capture cannot overwrite each other. Fetch the
captures in TWRP:

```sh
python3 scripts/b2l-device.py shots out/logs/manual --serial <adb serial>
```

The command writes `shots.json` and one PNG per valid slot. `count` is the
number of captures since the ring was first created and `dropped` counts
requests that could not be saved (for example before iOS presents its first
frame).

## GPU against CPU

`tests/plans/tour-cpu.txt` is `tour.txt` with `bootarg b2l_gpu_ui=0` first.
That keeps the GPU library out of backboardd, so the second run is the native
CPU reference:

```sh
python3 scripts/b2l-device.py test tests/plans/tour.txt --run 900 --output out/logs/gpu
python3 scripts/b2l-device.py test tests/plans/tour-cpu.txt --run 900 --output out/logs/cpu
python3 scripts/b2l-compare.py out/logs/gpu out/logs/cpu --output out/logs/compare
```

## iOS logs

`B2L_SERIAL=<adb serial> python3 scripts/pull-b2l-unified-logs.py --output DIR
--include-crash-reports` exports the unified log and crash reports. Mandiant
macos-UnifiedLogs (`unifiedlog_iterator -m log-archive`) decodes them once the
`uuidtext` children are copied, not linked, to the archive root. Keep only the
newest `Persist` and `Special` files outside the archive tree: the decoder
walks folders recursively, and the full set is about 48 GB of JSON.

## Limits

- The kernel picks the region by reading the HFS header on every boot. If the
  volume grows, the region moves or disappears; it never overlaps the volume.
- Injected touches use the real HID path but bypass the digitizer, so touch
  hardware is not tested.
- A build that hangs before the loader arms the watchdog still needs the
  buttons.
