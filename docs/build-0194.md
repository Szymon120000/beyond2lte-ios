# Build 0194: Display Zoom scaling and the missing root fixes

Status: built by CI; device boot and reflash pending owner approval.

## Display Zoom no longer faults and now fills the panel

The first unit boots with iOS Display Zoom persisted, so its first
presentation is a 1125x2436 surface (bytes per row 4608) into the 1440x2904
area below the camera band. Two things went wrong:

- The fill path copied 1125-pixel rows with the kernel `memmove`. The last
  store in `memmove` is a wide, overlapping store; 1125*4 = 4500 bytes is not a
  multiple of 8, so it landed on a 4-byte-aligned address in the write-combined
  panel mapping and raised an alignment fault
  (`pc -> _memmove +0x90`, `lr -> AppleCLCD::runCopy +0xc04`, `far` in panel
  memory). `b2l_copy_row` now issues 8-byte stores only at 8-aligned
  destinations and finishes with byte stores. `b2l_blit` and
  `b2l_blit_dirty` both use it.
- The swap record carries a source rectangle (layer `a`, 1125x2436) and a
  destination rectangle (layer `b`, 1440x2904). The copy path ignored the
  source rectangle and clipped to 1125x2436, leaving the rest of the panel
  untouched. `AppleCLCD::Layer` now keeps both rectangles; when they differ,
  `b2l_blit_scale` resamples the source into the destination. Each destination
  row is assembled in a small cached buffer and written with `b2l_copy_row`, so
  panel memory still only sees aligned wide stores. Equal rectangles keep the
  existing straight-copy and dirty-span paths, so a normal boot is unchanged.

The zoom path writes the whole presented rectangle (about 16.7 MB) per frame
because resampling changes every pixel; the dirty comparison does not apply.
Nearest-neighbour was chosen for a bounded, predictable cost. `tests/test_blit_scale.py`
compiles the real header and checks the 1125x2436 to 1440x2904 mapping, a
sub-rectangle, and rejection of out-of-bounds rectangles under
ASan/UBSan/alignment.

## Root image: apply the documented fixes

The CI userspace recipe ran `prepare-ios-root.py` and the ARM64e precompiler but
not the two root fixes that the manual recipe runs afterwards:

- `scripts/patch-ca-software-surface.py` (build 0107): makes Core Animation's
  software surface wrapper register the surface, so
  `CA::OGL::Context::push_surface` no longer asserts and takes SpringBoard with
  it when Home leaves an app.
- `scripts/disable-unsupported-daemons.py` (builds 0106/0157/0193): disables
  launchd jobs whose hardware this port does not provide.

Both now run in the CI root step, after `b2l-precompile --write` (the CA patch
replaces a NOP that step leaves) and with `--dry-run` and `--verify` around the
write. The kernel-side build 0106 fixes (256 KiB entitlement slots, empty DER
blob) were already in the tree.

## Touch diagnostic

The second unit reports a large event backlog (left counts of 32–36) but
almost no parsed coordinate events, and touch is reported to work only in the
bottom part of the panel. Three fixes follow the working UEFI driver
(`B2LTouchDxe`) and the Samsung driver:

- **Overflow is cleared, not misread.** A left count of 32 or more means the
  controller queue has overflowed; `B2LTouchDxe` clears it with command
  `0x62`. The old path read 31 records anyway, which only returned stale
  data. The first record is still delivered, then the queue is cleared.
- **Status events are handled.** Event id 1 was ignored. An ESD or watchdog
  boot-complete status now releases the contact and schedules the same
  reinitialisation the boot path uses (rate-limited to once per second). A
  queue-full status releases the contact, because its release event may have
  been the one the controller dropped.
- **Diagnostics stay bounded.** The first eight rejected *coordinate* records
  are logged with the parse result, and `B2L INPUT PERF` carries an event-id
  histogram (`ids=coord,status,error,reserved`). Boot-time status records
  cannot spend the eight-line budget.

No coordinate mapping change is made without that evidence.
