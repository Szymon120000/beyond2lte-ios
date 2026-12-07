# GPU compositor: Core Animation's OpenGL ES renderer on the Mali-G76

Status: host-side only. Written and host-tested on 2026-11-22.
**Nothing here has run on the phone.** It is off unless the
boot argument `b2l_gles=1` is set. See [Verification](#verification) for what
was and was not checked, and [Device test plan](#device-test-plan).

## Why a second GPU path

The [translation layer](gpu-translation-layer.md) hooks
`CA::OGL::SWContext::draw_elements` and moves the draws it has proven to the
GPU with this project's own shaders. Everything else stays on the CPU: blurs,
masks, vibrancy, and every draw kind nobody has written a shader for.

QuartzCore still ships a complete OpenGL ES renderer, `CA::OGL::GLESContext`.
It is what `CARenderer` uses for an `EAGLContext`. If the window server's
context is that class, every draw Core Animation knows becomes a GL call, and
a GL driver for the Mali does the rest. The driver exists: Mesa's Panfrost
supports the G76 (Bifrost, architecture 7). What is missing is everything
between the two, which is this document.

The translator stays. It is the default GPU path, and the fallback when this
one is off or fails.

## Layers

```
backboardd
  CA::WindowServer::Server::sw_renderer()      entry wrapped by libb2l-gles
    CA::OGL::GLESContext                        QuartzCore's own class, unchanged
      GL calls through a "macro context":       a table of function pointers
      EAGL calls: attachImage:toCoreSurface:,   on an Objective-C object
                  texImageIOSurface:...
  ---------------- libb2l-gles.dylib ----------------
    b2l_ca_hook.c      wraps three QuartzCore entries, makes the object
    b2l_eagl.c         the table and the surface calls Core Animation makes
    b2l_gl.c           contexts, IOSurface textures (Mesa frontend)
    Mesa 25.0.7        GL state tracker, GLSL compiler, Panfrost (Bifrost)
    b2l_drm.c          the libdrm calls Panfrost makes
    b2l_drm_iokit.c    ... carried out on the B2LMali buffer-object client
  ---------------- IOKit user client, type 1 ----------------
kernel
  B2LMali.cpp          buffer objects, IOSurface import, job chains
  b2l_mali_bo.h        address arena, handle table, job results
  b2l_mali_core.h      power, reset, MMU, job slots (unchanged)
Mali-G76 MP12
```

### Kernel: the buffer-object client

`B2LMali` gains a second user client, opened with type 1. It refuses to open
unless `b2l_gles=1`. It shares the runtime of the drawing client (page tables,
core power, idle timer, ACPM clock) and the two exclude each other: whichever
opens first owns the GPU until it closes.

What Panfrost needs from a kernel, and what it gets here
(`xnu-overlay/iokit/Kernel/arm/b2l_mali_uapi.h`):

| Panfrost (Linux DRM) | Here |
| --- | --- |
| `GET_PARAM` | `kB2LMaliBoInfo`: the identification registers, read once |
| `CREATE_BO`, `GET_BO_OFFSET` | `kB2LMaliBoCreate`: wired, zeroed memory at a GPU address the kernel picks |
| `MMAP_BO` + `mmap` | `IOConnectMapMemory64` with the handle as the memory type |
| GEM close | `kB2LMaliBoFree` |
| PRIME import of a dma-buf | `kB2LMaliBoImport`: an IOSurface by id, mapped whole, held until freed |
| `SUBMIT` | `kB2LMaliBoSubmit`: one job chain, run to completion |
| `WAIT_BO`, sync objects | `kB2LMaliBoWait` and the job number each submit returns |
| `MADVISE` | not needed: nothing is ever purged |

Decisions:

- **Addresses.** Buffer objects live in `0x44000000..0xC0000000` (1984 MiB),
  below 4 GiB as on Linux. That span needs 992 last-level tables, which fits
  the 1024 tables (4 MiB, contiguous) the runtime already allocates on the
  device. The arena is a bitmap, one bit per page, first fit from a moving
  hint so a freed address is not the next one handed out.
- **Jobs are synchronous.** `kB2LMaliBoSubmit` returns when the chain has
  finished, as the drawing client's submit does. Panfrost's two submits per
  frame (vertex/tiler, then fragment) therefore run in order with no
  scheduler. Each gets a job number; the last 64 results are kept, so a
  "fence" is a number and waiting on it returns at once. An asynchronous
  queue can be added behind the same interface.
- **Tiler heap.** Panfrost reserves a large growable heap and Linux backs it
  on page faults. Here its address range is reserved in full and the first
  `b2l_gles_heap_mb` (default 32, what the translator uses) are backed. A
  frame that needs more faults and is reported.
- **Page entries are inner-shareable, and bus coherency is off.** This is
  the setup Panfrost runs with on this phone under Linux (the
  `exynos9820` entry of the pmOS kernel: AArch64 4 KiB tables, memory
  attribute `0x88`, `COHERENCY_ENABLE` = 31, pages inner-shareable), where it
  took glmark2 from 38 job faults a run to none. Three parts:
  - memory attribute `0x88` (write-back, Mali's own sharing rule): what every
    mapping here has always used;
  - shareability 3 in the page entries. With attribute `0x88` that means
    sharing between the GPU's own cores, which is what a tiler job reading
    its vertex job's output needs (the d200p fork saw stale vertex data with
    0). The value was 2 (outer-shareable) until the first device run was
    prepared; the Mali rule is that write-back memory may not be inner- or
    outer-shareable *with the CPUs* while coherency is off, and with `0x88`
    3 is the encoding that does not ask for that. `b2l_gpu_pt_sh=N` overrides;
    the drawing client's default (0) is unchanged;
  - `COHERENCY_ENABLE` = 31 ("none") written after every soft reset, which
    puts back 0 (ACE-Lite). `b2l_gpu_coherency=N` overrides (31, 0, 1;
    anything else keeps the reset value). Without the argument the drawing
    client and the boot self-test keep the reset value they have always run
    with; with it, the boot self-test runs with the value too, so
    `b2l_gpu_coherency=31` alone is a cheap check that the write does no
    harm (`bad_pixels=0`, `self test passed`).
- **TLB.** The whole address space is flushed after every power-up and before
  the first job after any mapping changed. Region flushes are not relied on.
- **CPU caches.** `COHERENCY_FEATURES` read 0 under XNU (build 0124) and 1
  (ACE-Lite offered) under Linux. The XNU read is taken before any reset with
  every core off; the driver now logs it three times (`before reset`,
  `coherency features=... after reset`, `cores on`) so one boot settles it.
  Either way the CPU caches are not coherent with the GPU. Memory of our own is
  cleaned and invalidated by the userspace library before each job (it knows
  which buffers the CPU can reach). IOSurfaces are handled in the kernel:
  before a job, each import whose seed moved since it was last cleaned; after
  a fragment job, each import marked as a render target, so the CPU does not
  read lines it cached before the GPU wrote them.
- **Limits.** 4096 handles; `b2l_gles_bo_mb` (default 768) MiB of our own
  memory; imports count only against the address arena.
- **A failed job** is reported when the hardware reports it, not after the
  one-second limit, and the GPU is reset as the drawing client does.

### Userspace: libdrm

Panfrost in Mesa 25.0 makes 17 distinct libdrm calls and 7 Panfrost ioctls
through `drmIoctl`. `userspace/gles/b2l_drm.c` implements exactly those on a
small backend interface (`struct b2l_drm_backend`): the IOKit backend on the
phone (`b2l_drm_iokit.c`), an in-process stand-in built from the same
`b2l_mali_bo.h` in the host tests (`b2l_drm_fake.c`). Mesa is built against
libdrm's own `xf86drm.h` (fetched, MIT) and a pkg-config file that points at
this implementation.

Sync objects live entirely in the library: a submit signals its `out_sync`
when the kernel returns. A "prime fd" for an IOSurface is a descriptor on
`/dev/null` that the library remembers the surface id for; `drmPrimeFDToHandle`
turns it into `kB2LMaliBoImport`.

Before each job the library cleans and invalidates the CPU caches (`dc civac`)
for every buffer the job names that the CPU has mapped. That is the
conservative rule: correct without knowing what Mesa wrote, and the first
thing to refine once the phone says what it costs (the `drm:` log line counts
the bytes and the time).

Three small patches to Mesa (`userspace/gles/patches/`):

1. the build option and target, and libdrm allowed on a system with no kernel
   DRM;
2. Panfrost's two calls that `mmap`/`munmap` a buffer on the DRM descriptor
   go to the library;
3. an imported buffer's size comes from the library instead of `lseek()`, and
   `panfrost_bo_import()` returns NULL for a refused import instead of
   asserting (in a release build that was a crash).

### Userspace: Mesa

Mesa 25.0.7 is the newest release whose Panfrost builds without an OpenCL C
compiler; later ones precompile shaders with LLVM. It is fetched at build time
(version and SHA-256 pinned in `scripts/build-gles.py`), unpacked into an
ignored directory and built with meson: Gallium Panfrost, OpenGL ES 2/3, no
EGL, GLX, GBM, LLVM, zstd or shader cache. EGL is left out because Mesa's EGL
needs its DRI loader and a DRM device node; a small Gallium target of our own
(`userspace/gles/b2l_gl.c`, in the manner of Mesa's OSMesa frontend) creates
the Panfrost screen on the libdrm above and gives the EAGL layer what it
needs: contexts with no window framebuffer, making one current, the GL
dispatch table, and an IOSurface plane as a texture's storage
(`resource_from_handle`, then `glEGLImageTargetTexture2DOES` through the
frontend's image callback). Nothing is copied: sampling reads the surface and
a framebuffer the texture is attached to renders into it.

The result is one library, `libb2l-gles.dylib` (14.4 MB): arm64e, built with
the same pointer-authentication switches as `b2l-gpu.dylib`, stripped, run
through `b2l-precompile` and ad-hoc signed. The precompiler step matters: an
arm64e image reaches every other library through authenticated stubs, and on
this CPU each is a trap into the kernel's emulator. Mesa calls `malloc`,
`memcpy` and `pthread_mutex_lock` constantly; 231 stub branches and 94 `LDAPR`
are rewritten at build time.

### Userspace: the EAGL layer

`GLESContext` asks its `EAGLContext` for four things (found by reading the
local 23G90 QuartzCore; nothing of it is in this repository):

- `-API`, which must answer 3;
- `-getMacroContextPrivate`: a structure whose first word is passed back as
  the first argument of every call, followed by the GL function table of
  Apple's `gliDispatch.h`. QuartzCore's GL renderer loads 61 of its entries;
- `-attachImage:toCoreSurface:invertedRender:`: give the texture bound to a
  target an IOSurface as its storage (display buffers);
- `-texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:`:
  the same for layer contents and Core Animation's own render targets.

`userspace/gles/b2l_eagl.c` is that context. On the phone
`b2l_ca_hook.c` wraps it in an object made with the Objective-C runtime's C
interface, so the library carries no compiled class.

The table and everything else that comes from Apple material is generated at
build time by `scripts/gen-gles-tables.py` into the ignored output directory:

- `b2l_gli_table.h`, from the macOS SDK's `gliDispatch.h` on the build
  machine: the entry order (975 entries), the SDK's own prototype for each of
  the 115 entries `b2l_eagl.c` implements (a wrong argument list fails to
  compile), and a logging stub for every other entry. iOS's table is longer
  than the SDK's: QuartzCore has one call at entry 1024, for
  `GL_APPLE_tile_order_rot`, which this driver does not offer. The table
  keeps stubs up to entry 1280.
- `b2l_ca_profile.h`, from the shared cache of the prepared root: see the next
  section. The generator also checks the SDK's table order against three
  calls in QuartzCore whose constants identify them, and stops the build if
  QuartzCore's GL renderer loads an entry that has no implementation.

Differences between what Core Animation asks for and what Mesa offers are
absorbed in the entries:

| Core Animation | Mesa |
| --- | --- |
| ARB shader-object entries, one handle type | `glCreateShader`/`glCreateProgram` and friends; each call finds out which the handle is |
| BGRA data into an `GL_RGBA` texture | internal format `GL_BGRA_EXT` |
| Apple pixel-store and texture parameters | dropped |
| `finish_object_APPLE` | `glFinish` |
| a surface whose rows are not a multiple of 64 bytes | rows rounded up to 64 at creation when it has no explicit plane; otherwise uploaded when only sampled, refused as a render target |
| a float written `1.h` in one generated shader | `1.0` |
| a sample variable used without its line (reported by the d200p fork) | when the compiler says exactly that, the sampler, coordinate and sample are added and the shader compiled again |

A texture on a surface that is attached to a framebuffer is reported to the
kernel as a render target (`B2L_BO_TARGET`). Shaders that fail to compile or
link are logged with their source.

### Userspace: pointing Core Animation at it

iOS 26's window server tries Metal and falls back to
`CA::WindowServer::Server::sw_renderer()`, which builds a `SWContext`. The
library's constructor wraps three QuartzCore functions. `gen-gles-tables.py`
finds them by symbol name in the local cache and writes their addresses, their
first four instructions (checked to be movable) and the structure offsets,
which it reads out of the instructions that use them, into
`b2l_ca_profile.h`. At run time the cache UUID and all three entries must
match before anything is patched.

1. `Server::sw_renderer()`. On the call that creates the renderer, the
   wrapper lets the original build its software context and renderer. It then
   opens the GPU, makes the GL context, runs two self-tests (the layer's own,
   and a clear into a real IOSurface read back through `IOSurfaceLock`), makes
   a `GLESContext` with QuartzCore's own `gles_new_context` on our object, and
   puts it in the software context's place in the server and the renderer.
   Any failure on the way leaves the software context where it is.
2. `CA::OGL::Context::push_surface()`. The GLES path never lists its display
   surfaces on the context's surface list, and `push_surface` asserts that
   they are (the same assertion `scripts/patch-ca-software-surface.py` fixes
   for the software context). The wrapper lists an unlisted surface for the
   duration of the call. It is not left listed, because the GLES context
   frees display surfaces without unlisting them.
3. `CA::IOMobileFramebuffer::swap_begin()`: everything drawn is finished on
   the GPU before the framebuffer driver reads the surface.

The translator (`b2l-gpu.c`) stands down when it finds this library loaded:
the GPU has one owner.

## Switching it on, and falling back

| Argument | Default | Meaning |
| --- | --- | --- |
| `b2l_gles=1` | 0 | Load `libb2l-gles` into backboardd and let the type 1 client open |
| `b2l_gles_retry=1` | 0 | Offer it again after backboardd restarts in the same boot |
| `b2l_gles_heap_mb=N` | 32 | Backed part of the tiler heap (8 to 256) |
| `b2l_gles_bo_mb=N` | 768 | Limit on buffer-object memory (64 to 2048) |
| `b2l_gles_flags=N` | 0 | Sum of the values below |

| Flag | Meaning |
| ---: | --- |
| 1 | No self-tests |
| 2 | Upload layer surfaces instead of using them in place (display buffers are still imported) |
| 4 | Ask for the GL error after every entry and log it |
| 8 | Log the first shader sources even when they compile |
| 16 | Do not offer `GL_EXT_shader_framebuffer_fetch` |
| 32 | No AFBC |
| 64 | No transaction elimination |
| 128 | No IDVS: separate vertex and tiler jobs |
| 256 | Open everything, then give up on purpose: tests the way back |

All are read when backboardd starts or when the client opens, so a test
plan's `bootarg` step can set them. `b2l_gpu_pt_sh` (default 3 here),
`b2l_gpu_coherency` (default 31 here), `b2l_gpu_as_flush` (default 1 here)
and `b2l_gpu_idle_ms` apply to this client too.

On a boot from the SD card no plan runs; the same arguments go into the
card's `b2largs` partition ([sd-card.md](sd-card.md#boot-arguments-on-the-card-b2largs)):

```sh
sudo python3 b2l-bootargs.py --dev /dev/disk/by-partlabel/b2largs --set "b2l_gles=1 b2l_gles_flags=256"
```

Fallback, in order:

- `b2l_gles` absent or 0: nothing of this is loaded, the type 1 client does
  not open, and backboardd starts exactly as it does without the library.
- The library is missing, the cache is not the one it was built for, an entry
  does not match, the GPU client does not open, Mesa does not start, or a
  self-test fails: the software context stays. The translator stood down when
  it saw the library, so this case is the plain CPU path.
- The prepared root's text is precompiled
  ([ARM64e -> ARM64](arm64e-precompile.md)): a pointer-authentication
  instruction at a wrapped entry has become a NOP. The profile records both
  the cache's word and the precompiled one, and the library accepts either;
  the hook replays the precompiled form.
- backboardd dies with the GLES context in use: the kernel offers the library
  to the first backboardd of a boot only. The restarted one gets the
  translator as before.
- `b2l_gpu_ui=0` turns off both GPU paths: neither library is loaded.

## Building and packaging

```sh
scripts/build-gles.py --target host        # for the tests, a few minutes
scripts/build-gles.py                      # arm64e, out/gles/ios/libb2l-gles.dylib
```

In CI, dispatch the workflow with `build_gles=true` (or put `[build-gles]` in
a push message).  That path does not build the 32 GB userspace image: it
extracts only `SystemOS` from the 23G90 IPSW, copies the whole shared cache
and its `.symbols` table to `out/gles/cache`, and runs
`build-gles.py --target ios --cache out/gles/cache --payload`.  The library
uses the installed iPhoneOS SDK version, so an older runner SDK is fine.
`--payload-only` publishes a library built earlier in the same run.

The first run fetches Mesa and libdrm, and reads the shared cache out of
`out/ipsw/ios26-userdata.hfs.img` (6 GB, once). `--out` moves the work
directory, which is worth doing when the repository is on a slow volume.

The library reaches the phone in one of two ways:

- **In BOOT** (what the unattended tests use). After `prepare-xnu.sh` and
  `build-gpu-library.py`, run `scripts/build-gles.py --payload`: it writes
  `bsd/kern/b2l_gles_payload.h` into the XNU tree, and the kernel built next
  publishes the library as `/usr/local/lib/libb2l-gles-<hash>.dylib` beside
  the translator's. The kernel grows by the size of the array, which is the
  library padded with zeroes to `PAYLOAD_RESERVE` (20 MiB, still 9.9 MiB
  inside the 55 MiB BOOT partition). A kernel built without that header
  carries no library.
- **In the root image**: `scripts/prepare-ios-root.py --gles-library
  out/gles/ios/libb2l-gles.dylib` copies it to
  `/usr/local/lib/libb2l-gles.dylib`. A kernel without a payload uses this
  copy if root owns it and nobody else can write it.

The fixed array size is what makes the fast iteration loop possible: a
library rebuilt after a userspace-only change fits the same array, and
`b2l-overnight/repack_gles.py --boot ... --library ...` rewrites the dylib
in an already packaged boot.img (the dyld cache tag in the two path strings
and the manifest are rewritten with it). No XNU/UEFI/BOOT build is needed
for a library that fits; a change to the kernel itself still needs one.

## Verification

All of it on the build machine. **None of it on the phone.**

| What | How | Result |
| --- | --- | --- |
| Kernel bookkeeping (arena, handles, heap, limits, job results), chain runner, page-entry lookup | `tests/test_mali_bo.py`, the real header under ASan/UBSan | passes |
| Library offer: large-payload writer, first-backboardd-only rule, the exec hook's setting | `tests/test_gles_seed.py`, `tests/test_exec_gpu_ui.py` | pass |
| libdrm layer on the stand-in kernel | `tests/test_gles_drm.py`, ASan/UBSan | passes |
| Mesa 25.0.7 with the three patches builds for macOS arm64 and for iOS arm64e | `scripts/build-gles.py` | both build and link |
| EAGL layer, GL state tracker, GLSL compiler, Panfrost for the G76, libdrm layer, up to the kernel boundary | `tests/test_gles_host.py` on the host library | passes: see below |
| Table order and offsets against the local QuartzCore | `scripts/gen-gles-tables.py` at build time | 61 entries in use, all 60 that the SDK names implemented |
| The iOS library: arm64e, only system libraries linked; after the precompiler no pointer-authentication instruction or `LDAPR` is left, and a scan of the disassembly finds nothing past ARMv8.2 (LSE atomics and half-float NEON are used) | `otool`, `b2l-precompile --verify`, `llvm-objdump` by hand | as expected |
| The kernel compiles and links with these changes, with and without the library payload | `scripts/build-kernel.sh` in a copy of the tree (`out/gles-check/`) | builds |
| Staging into a root | `tests/test_prepare_gles_library.py` | passes |

What the host test shows: the calls Core Animation makes are accepted without
a GL error; Core Animation-style shaders, including one that reads the
destination with `gl_LastFragData`, compile for Bifrost and link; a display
buffer set up as `GLESContext::make_buffer_current` does it is imported, not
copied; the fragment job names it, and the job's framebuffer descriptor points
at the surface's GPU address; and Mesa's own decoder (`PAN_MESA_DEBUG=trace`)
walks every job chain the test submits, with IDVS and without.

What it cannot show, because no job runs: a single pixel. Whether the GPU
draws what Panfrost describes, whether pages mapped shareable fix the stale
vertex data the fork saw, what cleaning the caches costs, whether 32 MiB of
tiler heap is enough for a real frame, and everything about Core Animation's
behaviour once it is on the GLES context: which shaders it generates on this
device, whether the display surface lifetime is as read from the binary,
whether the window server does anything on its Metal or software paths that
the GLES context does not expect.

## Device test plan

Nothing here has been done. Each step needs the phone and the owner's OK.

**Build.** `prepare-xnu.sh`, `build-gpu-library.py` (the translator must be
the one from this tree, which stands down), `build-gles.py --payload`,
`build-kernel.sh`, then the firmware and `package-boot.py` as for any build.
The kernel is 14.4 MB larger than before (35.96 MB in the build check), which
makes a BOOT image of about 40.6 MB in a 55 MiB partition; `package-boot.py`
and `b2l-device.py` check that as they always do.

**0. No argument.** `tests/plans/tour.txt` as it is. Nothing may change. The
log shows `B2L GLES: library publication error=0 bytes=...` and no other
`B2L GLES` line: the library is in the root and nobody loads it.

**1. The way back first.** `tests/plans/gles-fallback.txt`
(`b2l_gles_flags=256`). Expected, in order:

```
B2L GLES: library offered to backboardd, start 1, source 1
B2L GPU UI: libraries selected for backboardd, GLES compositor included
B2L GPU UI: GLES compositor library loaded: translator standing down
B2L GLES: buffer objects at 0x44000000..0xc0000000, 768 MiB of memory, heap backed to 32 MiB, options 0x100
B2L GPU: runtime options idle_ms=50 as_flush=1 pt_sh=3 (default for buffer objects)
B2L GPU: coherency features=0x... enable after reset=0x0 now=0x1f (none written, default for buffer objects)
B2L GLES: buffer-object client opened by pid ...
B2L GLES: hook: installed, QuartzCore slide 0x...
B2L GLES: eagl: context on Mali-G76 (Panfrost), OpenGL ES 3.1 Mesa 25.0.7, options 0x100
B2L GLES: eagl: self-test passed (step 0)
B2L GLES: hook: IOSurface self-test passed (step 0, pixel 0xff4080bf)
B2L GLES: hook: asked to give up (b2l_gles_flags bit 8); staying on the software renderer
```

This one run proves the library loads in backboardd, the entries match, the
client opens, Panfrost starts on the real GPU, **the GPU draws what Mesa asks
(both self-tests compare pixels)**, and that giving up leaves a working
software UI: the shots must match a `tour-cpu.txt` run. If a self-test fails,
its line names the step and the pixels it read; `b2l_gles_flags` 32, 64 and
128, then `b2l_gpu_pt_sh=2` and `0`, then `b2l_gpu_coherency=0`, are the
things to vary.

**2. The window server on GLES.** `tests/plans/gles-check.txt`. After the
lines above (options 0x0, no "give up"):

```
B2L GLES: hook: window server renderer is CA::OGL::GLESContext 0x... (software context 0x... set aside)
B2L GLES: hook: first unlisted surface 0x... pushed
B2L GLES: eagl: N calls, N draws, ... 0 stub calls; drm N jobs 0 failed, ...
```

`hook: first unlisted surface` shows `push_surface` took a display surface.
The `eagl:` summary comes every five seconds while Core Animation draws.
Things to look for in it and around it: `shaders (N failed` with the `log|`
and `src|` lines that follow the first failures; `stub calls` with `entry N
(...) is not implemented`; `refused` with the `attachImage refused` or
`texImageIOSurface refused` line that names the surface's format and row
length; `B2L GLES: job N at 0x... status 0x...` and the fault address after
it. Shots `lock` and `home` say whether a picture arrived.

If backboardd dies, the log has `B2L GLES: closed with ...` and then `B2L
GLES: backboardd started again, library not offered a second time`; the rest
of the run is on the translator.

**3. Against the CPU.** The same shots three ways:

```sh
python3 scripts/b2l-device.py test tests/plans/gles-tour.txt --run 900 --output out/logs/gles
python3 scripts/b2l-device.py test tests/plans/tour-cpu.txt  --run 900 --output out/logs/cpu
python3 scripts/b2l-device.py test tests/plans/tour.txt      --run 900 --output out/logs/translator
python3 scripts/b2l-compare.py out/logs/gles out/logs/cpu --output out/logs/gles-vs-cpu
python3 scripts/b2l-compare.py out/logs/gles out/logs/translator --output out/logs/gles-vs-translator
```

`b2l-compare.py` reports differing pixels per shot, their bounding box, black
16-row bands and blank frames. Differences are expected where the software
renderer leaves things out that GLES draws; the sheets show which.
`gles-tour-plain.txt` (flags 240) and `gles-tour-upload.txt` (flags 2) narrow
a difference down to the driver's options or to surface import.

**4. Speed.** Frame counts in `results.json` for `gles-tour.txt` against the
two other runs, and the kernel's `B2L GLES: N jobs, run ... ms, caches ... ms`
line: GPU time against cache-cleaning time. Then `b2l_gpu_idle_ms=500`.

**Rolling back.** The arguments live in the plan, not on the phone: a run
without `b2l_gles=1` is the old behaviour on the same BOOT image. The
published library stays in `/usr/local/lib` and is inert. Flashing the
previous BOOT image removes the kernel side entirely.

### From the SD card

The plans above need the UFS root. With the root on the card the steps are
the same and the arguments come from `b2largs`; the log is read with
`adb shell log 200000` or from `b2llog`. Before each step: boot Linux, set the
arguments, boot iOS. Every boot must show `B2L ARGS: card arguments applied:
...` with exactly the text set (or `none set`), and as on every boot

```
B2L GPU: before reset coherency_features=0x... coherency_enable=0x... jm_config=0x...
B2L GPU: coherency features=0x... enable after reset=0x0 now=0x0 (reset value kept, default)
B2L GPU: cores on coherency_features=0x... coherency_enable=0x0
B2L GPU: run=0 job done ns=... bad_pixels=0 first=0xff2040c0     (four runs)
B2L GPU: pass tiler_ns=... fragment_ns=... bad_pixels=0
B2L GPU: self test passed
```

| Step | `b2largs` text | Shows |
| --- | --- | --- |
| D0a | `--clear` | Nothing changed: `B2L ARGS: ... none set`, `B2L GLES: library publication error=0 bytes=...`, no other `B2L GLES` line, UI as before on the translator |
| D0b | `b2l_gpu_coherency=31` | The write is harmless: `now=0x1f (none written, b2l_gpu_coherency)` twice (self-test, then the translator's start), `bad_pixels=0`, `self test passed`, UI as before, no `B2L GPU: job` fault lines, no `coherency enable was` line |
| D1 | `b2l_gles=1 b2l_gles_flags=256` | The rehearsal of step 1 above, ending in `asked to give up`; UI on the software renderer |
| D2 | `b2l_gles=1` | Step 2 above: the window server on GLES |

If D2 shows faults or a wrong picture, vary one thing per boot:
`b2l_gles=1 b2l_gpu_pt_sh=2`, `b2l_gles=1 b2l_gpu_coherency=0`,
`b2l_gles=1 b2l_gles_flags=240` (no AFBC, transaction elimination, IDVS or
framebuffer fetch), `b2l_gles=1 b2l_gles_flags=2` (upload instead of import).
To go back: `--clear`.

## Open points

- **Memory.** Buffer objects are wired kernel memory, up to the limit. The
  Panfrost buffer cache keeps freed buffers for reuse; how much it holds in
  a real session is unknown.
- **Cache cleaning.** Every mapped buffer a job names, whole, before every
  job; every render-target surface, whole, after every fragment job. Correct
  by construction and certainly more than needed.
- **Synchronous jobs.** The CPU waits in the kernel while the GPU runs, with
  the runtime lock held, polling. An interrupt-driven queue fits behind the
  same interface.
- **Tiler heap.** No growth on fault. A frame that overruns the backed part
  faults, is logged with the fault address, and is lost.
- **Formats.** BGRA, RGBA, half-float RGBA, L8, A8, LA8 and the two planes of
  420v/420f map to Mali formats. Anything else is refused and logged.
- **One context.** One GLES context per process, for the first server that
  asks. Other displays stay on software.
- **This cache only.** The profile is generated for the cache in the prepared
  root. Another iOS build needs a rebuild, and the generator stops if it does
  not recognise the code.
