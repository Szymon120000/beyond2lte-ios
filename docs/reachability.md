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

If the row is still missing, the cache was regenerated after the edit; check
that the receipt's `patched_sha256` is still the file's first `logical`
bytes and that the backup name is still
`com.apple.MobileGestalt.b2l-before-profile-v2.plist`.
