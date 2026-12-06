#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Build libb2l-gles: Core Animation's GLES renderer on the Mali (docs/gpu-compositor.md).

Fetches Mesa and libdrm (both MIT, versions and SHA-256 pinned below) into an
ignored directory, applies userspace/gles/patches, adds this project's Gallium
target (userspace/gles) and builds one library with meson:

  --target ios    arm64e for backboardd, with the B2LMali backend (default)
  --target host   this machine, with the stand-in kernel, for tests/test_gles_*.py

Nothing downloaded or generated is repository content. The tables generated
from the local macOS SDK and the local iOS shared cache (scripts/gen-gles-tables.py)
stay in the output directory as well.

  --payload       also write bsd/kern/b2l_gles_payload.h into the XNU tree, so
                  the next kernel build carries and publishes the library
"""
import argparse
import hashlib
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[1]
GLES = ROOT / 'userspace/gles'
KERNEL = ROOT / 'xnu-overlay/iokit/Kernel/arm'

MESA = ('mesa-25.0.7', 'https://archive.mesa3d.org/mesa-25.0.7.tar.xz',
        '592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6')
LIBDRM = ('libdrm-2.4.124', 'https://dri.freedesktop.org/libdrm/libdrm-2.4.124.tar.xz',
          'ac36293f61ca4aafaf4b16a2a7afff312aa4f5c37c9fbd797de9e3c0863ca379')
# Build tools for the private environment (meson's own requirements for Mesa).
TOOLS = ['meson==1.12.1', 'mako==1.4.3', 'pyyaml==6.0.4', 'packaging==26.3']
PAYLOAD_LIMIT = 48 * 1024 * 1024        # B2L_GLES_PAYLOAD_LIMIT in b2l_gles_seed.h
# The kernel's payload array is the published library's size, and the library
# is published by exact read-back, so the array is padded with zeroes to this
# size. The result is that every kernel built with it has the same capacity:
# a rebuilt library that fits can be dropped into an already built boot.img
# (b2l-overnight/repack_gles.py) instead of rebuilding XNU, UEFI and BOOT.
# 20 MiB leaves ~9.9 MiB of the 55 MiB BOOT partition free and ~6.5 MiB of
# headroom over the library as it stands; both are checked by package-boot.py.
PAYLOAD_RESERVE = 20 * 1024 * 1024
PTRAUTH_OFF = ['-fno-ptrauth-returns', '-fno-ptrauth-calls', '-fno-ptrauth-intrinsics']


def run(command, **kwargs):
    print('+', ' '.join(str(c) for c in command), flush=True)
    subprocess.run([str(c) for c in command], check=True, **kwargs)


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def fetch(out, item):
    name, url, expected = item
    archive = out / 'dl' / url.rsplit('/', 1)[1]
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        print('fetching', url, flush=True)
        request = urllib.request.Request(url, headers={'User-Agent': 'build-script'})
        with urllib.request.urlopen(request) as response, open(str(archive) + '.part', 'wb') as stream:
            shutil.copyfileobj(response, stream)
        os.replace(str(archive) + '.part', archive)
    actual = sha256(archive)
    if actual != expected:
        raise SystemExit(f'{archive}: SHA-256 {actual}, expected {expected}')
    return archive


def patch_stamp():
    digest = hashlib.sha256()
    for patch in sorted((GLES / 'patches').glob('*.patch')):
        digest.update(patch.name.encode() + b'\0' + patch.read_bytes())
    return digest.hexdigest()


def unpack(out, item, archive, patches):
    """Unpack once; again when the patches change. Links are left out: the
    build needs none of them, and the output may sit on a volume without."""
    name = item[0]
    tree = out / 'src' / name
    stamp = tree / '.b2l-stamp'
    want = item[2] + (':' + patch_stamp() if patches else '')
    if stamp.exists() and stamp.read_text() == want:
        return tree
    if tree.exists():
        shutil.rmtree(tree)
    tree.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive) as tar:
        members = [m for m in tar.getmembers()
                   if (m.isreg() or m.isdir()) and (m.name == name or m.name.startswith(name + '/'))]
        tar.extractall(tree.parent, members=members, filter='data')
    if patches:
        for patch in sorted((GLES / 'patches').glob('*.patch')):
            run(['patch', '-p1', '--no-backup-if-mismatch', '-i', patch], cwd=tree)
    stamp.write_text(want)
    return tree


def overlay(mesa, generated):
    """Our Gallium target: every source of userspace/gles, the two kernel
    interface headers, and the generated tables."""
    target = mesa / 'src/gallium/targets/b2l'
    target.mkdir(parents=True, exist_ok=True)
    sources = [p for p in GLES.iterdir() if p.suffix in ('.c', '.h', '.m') or p.name == 'meson.build']
    sources += [KERNEL / 'b2l_mali_uapi.h', KERNEL / 'b2l_mali_bo.h']
    sources += [p for p in generated.glob('*.h')]
    wanted = {p.name for p in sources}
    for old in target.iterdir():
        if old.is_file() and old.name not in wanted:
            old.unlink()
    for source in sources:
        destination = target / source.name
        data = source.read_bytes()
        if not destination.exists() or destination.read_bytes() != data:
            destination.write_bytes(data)        # keep times of unchanged files: ninja
    return target


def prefix(out, libdrm):
    """Headers of the real libdrm and a pkg-config file. The functions are
    ours (b2l_drm.c) and are linked into the library itself."""
    root = out / 'prefix'
    include = root / 'include'
    (include / 'libdrm').mkdir(parents=True, exist_ok=True)
    (root / 'lib/pkgconfig').mkdir(parents=True, exist_ok=True)
    shutil.copy(libdrm / 'xf86drm.h', include / 'xf86drm.h')
    for header in (libdrm / 'include/drm').glob('*.h'):
        shutil.copy(header, include / 'libdrm' / header.name)
    version = LIBDRM[0].split('-', 1)[1]
    (root / 'lib/pkgconfig/libdrm.pc').write_text(
        f'prefix={root}\nincludedir=${{prefix}}/include\n\nName: libdrm\n'
        f'Description: libdrm headers; the implementation is b2l_drm.c\nVersion: {version}\n'
        'Cflags: -I${includedir} -I${includedir}/libdrm\nLibs:\n')
    return root


def tools(out):
    """meson and the Python modules Mesa's build needs, in their own
    environment so nothing is installed into the user's Python."""
    env = out / 'venv'
    stamp = env / '.b2l-stamp'
    want = ' '.join(TOOLS)
    if not stamp.exists() or stamp.read_text() != want:
        if env.exists():
            shutil.rmtree(env)
        run([sys.executable, '-m', 'venv', '--copies', env])
        run([env / 'bin/python', '-m', 'pip', 'install', '--quiet', '--disable-pip-version-check'] + TOOLS)
        stamp.write_text(want)
    return env


def sdk_path(name):
    return subprocess.check_output(['xcrun', '--sdk', name, '--show-sdk-path'], text=True).strip()


def sdk_version(name):
    return subprocess.check_output(['xcrun', '--sdk', name, '--show-sdk-version'], text=True).strip()


def machine_files(out, target):
    """meson native/cross description for the target."""
    quoted = lambda items: '[' + ', '.join(repr(str(i)) for i in items) + ']'
    path = out / f'{target}.ini'
    if target == 'ios':
        sdk = sdk_path('iphoneos')
        # The hosted runner may have an older iPhoneOS SDK than the phone's
        # iOS 26; build against whatever is installed, as build-gpu-library.py
        # does. The CA profile still comes from the phone's own shared cache.
        version = sdk_version('iphoneos')
        link = ['-target', f'arm64e-apple-ios{version}', '-isysroot', sdk]
        # As b2l-gpu.dylib: pointer authentication would trap into the kernel
        # emulator on every call. (The driver refuses these when only linking.)
        flags = link + PTRAUTH_OFF
        text = f'''[binaries]
c = {quoted(['xcrun', '--sdk', 'iphoneos', 'clang'])}
cpp = {quoted(['xcrun', '--sdk', 'iphoneos', 'clang++'])}
objc = {quoted(['xcrun', '--sdk', 'iphoneos', 'clang'])}
ar = {quoted(['xcrun', '--sdk', 'iphoneos', 'ar'])}
strip = {quoted(['xcrun', '--sdk', 'iphoneos', 'strip'])}
pkg-config = 'pkg-config'

[built-in options]
c_args = {quoted(flags)}
cpp_args = {quoted(flags)}
objc_args = {quoted(flags)}
c_link_args = {quoted(link)}
cpp_link_args = {quoted(link)}
objc_link_args = {quoted(link)}

[properties]
needs_exe_wrapper = true

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'
'''
        option = '--cross-file'
    else:
        text = "[binaries]\npkg-config = 'pkg-config'\n"
        option = '--native-file'
    path.write_text(text)
    return [option, str(path)]


def configure(out, mesa, env, root, target, debug):
    build = out / f'build-{target}'
    environment = dict(os.environ)
    environment['PATH'] = f"{env / 'bin'}:{environment['PATH']}"
    environment['PKG_CONFIG_LIBDIR'] = str(root / 'lib/pkgconfig')
    environment.pop('PKG_CONFIG_PATH', None)
    options = [
        '-Dgallium-drivers=panfrost', '-Dvulkan-drivers=', '-Dplatforms=',
        '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=enabled', '-Dshared-glapi=enabled',
        '-Dglx=disabled', '-Degl=disabled', '-Dgbm=disabled', '-Dllvm=disabled', '-Dzstd=disabled',
        '-Dzlib=disabled', '-Dexpat=disabled', '-Dxmlconfig=disabled', '-Dshader-cache=disabled',
        '-Dlibunwind=disabled', '-Dvalgrind=disabled', '-Dbuild-tests=false', '-Dtools=',
        '-Dvideo-codecs=', '-Dgallium-va=disabled', '-Dgallium-vdpau=disabled', '-Dgallium-xa=disabled',
        '-Dandroid-libbacktrace=disabled', '-Dlmsensors=disabled', '-Dperfetto=false',
        '-Dbuildtype=' + ('debugoptimized' if debug else 'release'),
        '-Db_ndebug=' + ('false' if debug else 'true'),
        '-Db2l-backend=' + ('iokit' if target == 'ios' else 'fake'),
    ]
    command = [env / 'bin/meson', 'setup', build, mesa] + machine_files(out, target) + options
    if (build / 'build.ninja').exists():
        command.insert(2, '--reconfigure')
    run(command, env=environment)
    return build, environment


def payload(library, xnu):
    data = library.read_bytes()
    if len(data) > PAYLOAD_LIMIT:
        raise SystemExit(f'library is {len(data)} bytes, over the kernel\'s {PAYLOAD_LIMIT}')
    tag = hashlib.sha256(data).hexdigest()[:12]
    # A zero tail is not part of the image (dyld reads only what the load
    # commands name), and it keeps the kernel's array the same size for every
    # build, so a local repack can replace the library in place.
    published = data + b'\0' * (PAYLOAD_RESERVE - len(data)) if len(data) <= PAYLOAD_RESERVE else data
    header = xnu / 'bsd/kern/b2l_gles_payload.h'
    # One string literal, not fourteen million array elements: the compiler
    # reads it in a second instead of a minute. Three octal digits per byte,
    # so no escape can run into the next character.
    with open(header, 'w') as stream:
        stream.write('/* Generated by scripts/build-gles.py; not repository content. */\n'
                     f'#define B2L_GLES_LIBRARY "/usr/local/lib/libb2l-gles-{tag}.dylib"\n'
                     f'#define B2L_GLES_STAGING "/usr/local/lib/.libb2l-gles-{tag}"\n'
                     '#ifndef B2L_GLES_SECTION\n'
                     '#define B2L_GLES_SECTION __attribute__((used, section("__TEXT,__b2l_gles")))\n'
                     '#endif\n'
                     f'B2L_GLES_SECTION static const unsigned char b2l_gles_library[{len(published)}] =\n')
        for i in range(0, len(published), 64):
            stream.write('"' + ''.join('\\%03o' % b for b in published[i:i + 64]) + '"\n')
        stream.write(';\n')
    # The kernel sources find the header with __has_include, which make's
    # dependency files know nothing about until it has been seen once.
    seed = xnu / 'bsd/kern/b2l_gles_seed.h'
    if seed.exists():
        os.utime(seed)
    print(f'{header}: {len(data)} bytes, library {tag}, published {len(published)}')
    if len(published) == len(data):
        print(f'warning: the library fills its payload array; a rebuild will not fit a local repack')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--out', type=pathlib.Path, default=ROOT / 'out/gles',
                    help='work and output directory (default: out/gles, ignored by git)')
    ap.add_argument('--target', choices=('ios', 'host'), default='ios')
    ap.add_argument('--fetch-only', action='store_true', help='fetch, verify and unpack the sources, nothing else')
    ap.add_argument('--debug', action='store_true', help='assertions and symbols')
    ap.add_argument('--jobs', type=int, default=os.cpu_count())
    ap.add_argument('--cache', type=pathlib.Path,
                    help='root of the iOS userspace for scripts/gen-gles-tables.py (see there)')
    ap.add_argument('--payload', action='store_true')
    ap.add_argument('--payload-only', action='store_true',
                    help='publish an already built --target ios library as the kernel payload')
    ap.add_argument('--xnu', type=pathlib.Path, default=ROOT / 'xnu')
    a = ap.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=True)

    # CI builds the library while the shared cache is available and publishes
    # it later, after prepare-xnu.sh has created the tree. Keep that second
    # step from fetching Mesa or re-reading the cache.
    if a.payload_only:
        if a.target != 'ios':
            raise SystemExit('--payload-only needs --target ios')
        library = out / 'ios/libb2l-gles.dylib'
        if not library.exists():
            raise SystemExit(f'{library} is missing: build --target ios first')
        payload(library, a.xnu)
        return

    mesa = unpack(out, MESA, fetch(out, MESA), patches=True)
    libdrm = unpack(out, LIBDRM, fetch(out, LIBDRM), patches=False)
    root = prefix(out, libdrm)
    if a.fetch_only:
        print('sources ready in', out / 'src')
        return
    generated = out / 'gen' / a.target
    generated.mkdir(parents=True, exist_ok=True)
    command = [sys.executable, ROOT / 'scripts/gen-gles-tables.py', '--output', generated, '--target', a.target]
    if a.cache:
        command += ['--cache', a.cache]
    run(command)
    overlay(mesa, generated)
    env = tools(out)
    build, environment = configure(out, mesa, env, root, a.target, a.debug)
    run(['ninja', '-C', build, '-j', str(a.jobs), 'src/gallium/targets/b2l/libb2l-gles.dylib'], env=environment)
    built = build / 'src/gallium/targets/b2l/libb2l-gles.dylib'
    library = out / a.target / 'libb2l-gles.dylib'
    library.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy(built, library)
    if a.target == 'ios':
        if a.debug:
            shutil.copy(library, library.with_suffix('.unstripped.dylib'))
        run(['xcrun', '--sdk', 'iphoneos', 'strip', '-x', library])
        # An arm64e image reaches every other library through authenticated
        # stubs, each a trap into the kernel's emulator on this CPU. The
        # root's files had those rewritten by the offline precompiler
        # (docs/arm64e-precompile.md); this library gets the same before it
        # is signed, or every malloc and memcpy Mesa makes would trap.
        precompile = out / 'b2l-precompile'
        run([ROOT / 'scripts/build-precompile.sh', precompile])
        run([precompile, '--write', '--quiet', library])
        run([precompile, '--verify', '--quiet', library])
        run(['/usr/bin/codesign', '--force', '--sign', '-', library])
    print(f'{library}: {library.stat().st_size} bytes, sha256 {sha256(library)[:16]}')
    if a.payload:
        if a.target != 'ios':
            raise SystemExit('--payload needs --target ios')
        payload(library, a.xnu)


if __name__ == '__main__':
    main()
