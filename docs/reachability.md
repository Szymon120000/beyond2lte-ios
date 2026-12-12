# Reachability (one-hand mode)

iOS installs the Reachability gesture only when
`+[SBReachabilityManager reachabilitySupported]` is true.  The method asks
MobileGestalt for `UIReachability`:

```
+[SBReachabilityManager reachabilitySupported]
    MGCopyAnswer("UIReachability")  ->  useReachability
    if (!useReachability && !SBReachabilityDomain.allowOnAllDevices)
        return NO;
    return !SBAccessibilityDefaults.reallyDisableReachability;
```

The preference itself, `SBReachabilityEnabled` in `com.apple.springboard`, is
enabled by default.  The port regenerates the MobileGestalt cache natively
from `/product`; that 38-entry cache contains `DeviceClass=iPhone`,
`ProductType=iPhone17,2`, artwork and display values, but **no
`UIReachability` answer**.  SpringBoard therefore hides
Settings > Accessibility > Touch > Reachability and never installs the
bottom-edge swipe, even though the display and touch path handle the gesture.

The MobileGestalt key is the obfuscated `m4UsCAgXhbdnwLebiyKMiw` (the public
`UIReachability` name).  `scripts/enable-reachability.py` finds
`com.apple.MobileGestalt.plist` through the HFS+ catalog and adds that answer
to `CacheExtra`.  It pads the binary plist back to its exact original length
with a harmless `b2l-padding` string, so no catalog record, extent or block
count changes.  The plist is the only thing written.

## Use

Phone in TWRP, adb visible, nothing mounted from the iOS userdata:

```sh
python3 scripts/enable-reachability.py --serial R58M414W7EV            # dry run
python3 scripts/enable-reachability.py --serial R58M414W7EV --write    # verified write
```

The tool requires TWRP, root and `ro.product.device=beyond2lte`.  It prints
the cache file's inode, extents and size, and refuses if the patched plist
cannot fit in the original file.  `--write` keeps a full copy of the original
allocation in `out/reachability-<serial>-<time>.bin` and a receipt next to it;
`--restore RECEIPT` writes the original bytes back.

The answer is read at the next iOS boot.  After booting:

1. Settings > Accessibility > Touch should list **Reachability** and it
   should be on.
2. Swipe down from the very bottom edge of the screen (the home-indicator
   area); the top half of the UI moves down.  Tap the empty area or swipe up
   to dismiss.

If the row is still missing, the cache was rewritten after the edit; check
that the receipt's `patched_sha256` is still the file's first `logical`
bytes.  On 2026-12-06 it was not: see below.

## On-device result: the edit does not persist

The first boot after a verified write (phone 2, `R58M414W7EV`) undid it.
Read back through TWRP with the phone quiescent:

| | current cache | `...b2l-before-profile-v2.plist` |
| --- | --- | --- |
| file id | 512547 | 486199 |
| created / modified | 2026-12-06T18:10:16Z | 2026-12-06T15:39:44Z |
| bytes / extents | 8250, `[(5998989,3)]` | 8250, `[(6029464,3)]` |
| SHA-256 | `0fd3933d…` | `0fd3933d…` |
| `CacheExtra` | 38 entries, no `m4UsCAgXhbdnwLebiyKMiw` | same |

The patch was written at 18:06:46Z and verified.  At 18:10:16Z, during the
next boot, the file was written again through HFS+ (the raw-block patch does
not update the catalog's modification time) and the key was gone.  The
kernel's one-time transition did not run: the log says
`B2L PROFILE: MobileGestalt refresh error=0`, not the "backed up" line.

So the cache is not a file the port can edit between boots.  The kernel guard
only stops *the kernel* from invalidating it once; native MobileGestalt still
owns the answers and rewrites a cache it considers stale.  The patch tool is
still a valid way to put an answer in place for a same-boot investigation
(e.g. from a root shell, with MobileGestalt restarted), but it cannot enable
Reachability after a reboot.

A fix has to sit above the cache:

- find the `SBReachabilityDomain` defaults key that backs
  `allowOnAllDevices` and set it in `com.apple.springboard` (the property
  names and keys are in SpringBoard's cstrings: `allowReachability` maps to
  `SBReachabilityEnabled`, `reallyDisableReachability` to
  `SBReallyDisableReachability`), or
- teach libMobileGestalt/SpringBoard to answer `UIReachability` for this
  device, in the root image, where a signed-system change already lives.

## Confirmed: the PrototypeTools archive sits above the cache

Disassembling PrototypeTools on the iOS 26 shared cache settles the archive's
location and shape:

- `-[PTDomainInfo uniqueIdentifier]` joins `domainGroupName` and `domainName`
  with `-` after stripping whitespace (`%@-%@`), so `SBReachabilityDomain`
  is `SpringBoard-Reachability`.
- `__PTPrototypeDirectory` is `<home>/Library/Prototyping`; for the mobile
  user that is `/private/var/mobile/Library/Prototyping`.
- `__SettingsArchiveDirectory` creates `<prototype>/Settings` with owner
  account `mobile`.
- A domain's settings archive is `<prototype>/Settings/<domainID>.settings`.
  It is a **binary** property list dictionary written atomically with
  `writeToFile:options:` (option 1).  The reader uses
  `propertyListWithData:options:format:error:` and rejects a non-dictionary
  archive.
- `-[PTDomainServer localSettingsOfClass:]` calls
  `_queue_archiveForDomainID:`, which reads that file and passes the
  dictionary to `+[PTSettings settingsFromArchiveDictionary:]`.
  `_internal_class` selects a subclass of the requested settings class; the
  remaining keys are applied to the new object.
- `-[SBReachabilitySettings setDefaultValues]` sets `allowOnAllDevices` to
  `NO`; `+[SBReachabilityManager reachabilitySupported]` ORs the current
  `rootSettings.allowOnAllDevices` into the MobileGestalt answer.

So this plain binary plist is enough, with no MobileGestalt change:

```
_internal_class   = SBReachabilitySettings
allowOnAllDevices = true
```

The kernel seeder (`xnu-overlay/bsd/kern/b2l_reachability_seed.h`) publishes
those exact bytes from `b2l_userspace_before_init` after journal replay,
gated by `b2l_reachability=1` (default on): it creates
`Library/Prototyping` and `Library/Prototyping/Settings` as uid/gid 501,
publishes the file as root:wheel 0644 through a synced staging hard link, and
verifies any existing file byte for byte.  `scripts/prepare-ios-root.py`
writes the same content into the prepared root.  Host coverage lives in
`tests/test-reachability-seed.py`.

## Capability is not the user toggle

`allowOnAllDevices` clears only the hardware gate.  SpringBoard keeps the
user's toggle in `-[SBReachabilityManager _reachabilityModeEnabled]`, seeded
at init from `SBAccessibilityDefaults.allowReachability`.
`-[SBAccessibilityDefaults _bindAndRegisterDefaults]` binds that property to
the default key `SBReachabilityEnabled`, and `reallyDisableReachability` to
`SBReallyDisableReachability`.  The capability answer is

```
reachabilitySupported = (UIReachability || allowOnAllDevices)
                        && !reallyDisableReachability
```

and the manager's enabled state is the separate `allowReachability` toggle
(plus temporary activation reasons), which `setReachabilityEnabled:` only
changes after `reachabilitySupported` passes.
`SBReachabilityEnabled` is on by default on this platform: disassembling
`-[SBAccessibilityDefaults _bindAndRegisterDefaults]` shows it binds
`allowReachability` to `kCFBooleanTrue` and `reallyDisableReachability` to
`kCFBooleanFalse`.  The pristine userdata confirms it: its
`private/var/mobile/Library/Preferences/com.apple.springboard.plist` holds only
`MCForceShowCloudConfigurationUI = false`, with no `SBReachabilityEnabled`
override.  A stock userdata therefore needs no toggle tap; only an archive that
was explicitly left off would.  If a run ever shows the row switched off, turn
it on at Accessibility > Touch > Reachability; that is a normal accessibility
default and persists in userdata, unlike the hardware gate.

## Bottom-edge pull geometry

The custom `SBReachabilityGestureRecognizer` rejects a touch that begins more
than `SBReachabilitySettings.systemWideSwipeDownHeight` above the bottom
edge; `-[SBReachabilitySettings setDefaultValues]` sets it to 200 **points**
(600 px at 3x), and the recognizer needs at least 10 points of downward
movement before it counts.  Pull plans therefore start inside that band and
end on the last display row (`y=2903`), not past the screen edge.

## First boot after a userdata migration

SpringBoard can delete everything in the Settings archive directory once.
Its startup migration compares the stored system build version with the
running one; when the comparison says the device was upgraded it sets
`shouldClearSettingsArchivesForMigration` on the PrototypeTools domain
server, whose `-init` enumerates the archive directory and removes each
entry.  On an unchanged build the comparison is equal and no clear happens.

The pristine userdata and the boot image agree on build `23G90`:
`com.apple.migration.plist` records `LastSystemVersion = 23G90` and
`DMUserDataDisposition.buildVersion = 23G90`, while the boot image's
`ProductBuildVersion` is `23G90`.  The first boot of this build is therefore
not an upgrade and should keep the seeded archive.  The kernel seeder runs on
every boot anyway, so a single lost first boot is not fatal; the next boot
publishes the archive again and the migration flag is already consumed.

The live `userdata-work.img` snapshot cannot answer this question by itself.
Its HFS+ catalog is readable, but the mobile home's file *data* reads as all
zeros: 7z reports a headers error and extracts zeros, and a read-only
`hfsfuse --force` mount lists every file yet returns zero bytes for both
`com.apple.migration.plist` and `com.apple.springboard.plist` (system files
such as `SystemVersion.plist` read correctly).  The image does not contain the
data blocks those catalog records point at, so the build comparison is settled
by the two-boot chain instead of by inspection.
Verification still has a second-boot plan,
`tests/plans/reach-verify-boot2.txt`; it repeats the Touch page and
bottom-edge pull after a clean reboot and is the authoritative check if the
first boot shows no Reachability row.

`scripts/b2l-reach-check.py` turns a run's screenshots into a verdict: it
OCRs the Touch shots for the row, reads the row's switch from the track colour
(green is on, grey is off - not from the value text), and measures the
bottom-edge pull.  A pull only counts when it both changes the frame and
leaves the top ~20% dark: Reachability moves the whole window down and
exposes the black wallpaper, while a scrolled list, a keyboard or a page
change keeps a lit navigation bar there.  A nearly black pull frame is
reported as a lost page, not as a shift.  Exit status is 0 pass, 1 row missing,
2 row present but the pull is not proven (switch off, scroll, or lost page),
3 incomplete.

`run_chain_phone2.sh` runs the checker after each boot and appends the result
to the waiting log, so a missing row, a present-but-off toggle, and a working
pull are distinguishable without watching the phone.  The second-boot plan
scrolls the Touch page back to the top before pulling, so the edge swipe
cannot turn into a list scroll that changes pixels without moving the window.


