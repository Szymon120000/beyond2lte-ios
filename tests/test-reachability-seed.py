#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The boot-time Reachability archive publication.

Runs the real b2l_reachability_seed() from the kernel header against stubs:
the payload is exactly the PrototypeTools archive SpringBoard reads, the
feature is on unless b2l_reachability=0, both directories are made for mobile,
and a failure never publishes or syncs a half-done state.
"""
from pathlib import Path
import plistlib
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'xnu-overlay/bsd/kern/b2l_reachability_seed.h'
text = HEADER.read_text()

defines = text[text.index('#define B2L_REACHABILITY_DIRECTORY'):text.index('/* Binary plist')]
body = text[text.index('static const unsigned char b2l_reachability_archive[]'):text.rindex('#endif')]

# The payload is the documented binary plist, not an opaque blob.
payload = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', body[body.index('{'):body.index('}')]))
archive = plistlib.loads(payload)
assert archive == {'_internal_class': 'SBReachabilitySettings', 'allowOnAllDevices': True}, archive

stubs = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
typedef int vfs_context_t;
typedef void *vnode_t;
#define B2L_MOBILE_ID 501
static vnode_t rootvnode;
static vnode_t vnode_mount(vnode_t v) { (void)v; return (vnode_t)1; }
#define MNT_WAIT 1
static int mkdir_error[2], mkdir_calls, publish_error, publish_calls, syncs, sync_error;
static const char *mkdir_path[2];
static char published_final[256], published_staging[256];
static unsigned char published[256];
static size_t published_bytes; static unsigned published_mode;
static const char *boot_arg;          /* NULL: absent, "0": off */
static int PE_parse_boot_argn(const char *name, void *value, int size) {
    (void)size;
    if (!strcmp(name, "b2l_reachability") && boot_arg) {
        *(int *)value = boot_arg[0] - '0';
        return 1;
    }
    return 0;
}
static int VFS_SYNC(vnode_t v, int f, vfs_context_t c) {
    (void)v; (void)f; (void)c; syncs++; return sync_error;
}
static int b2l_user_directory(const char *path, unsigned uid, unsigned gid, vfs_context_t c) {
    (void)c;
    assert(uid == 501 && gid == 501);
    assert(mkdir_calls < 2);
    mkdir_path[mkdir_calls] = path;
    return mkdir_error[mkdir_calls++];
}
static int b2l_apps_publish(const char *final, const char *staging,
    const unsigned char *data, size_t bytes, unsigned mode, vfs_context_t c) {
    (void)c;
    publish_calls++;
    assert(strlen(final) < sizeof(published_final) && strlen(staging) < sizeof(published_staging));
    strcpy(published_final, final); strcpy(published_staging, staging);
    assert(bytes <= sizeof(published));
    memcpy(published, data, bytes); published_bytes = bytes; published_mode = mode;
    return publish_error;
}
'''

main = r'''
static void reset(void) {
    boot_arg = NULL; memset(mkdir_error, 0, sizeof(mkdir_error));
    mkdir_calls = publish_calls = syncs = sync_error = publish_error = 0;
    published_bytes = 0; published_mode = 0;
}
int main(void) {
    /* Default on: mobile-owned directories, then the archive, then one sync. */
    reset();
    b2l_reachability_seed(0);
    assert(mkdir_calls == 2 && publish_calls == 1 && syncs == 1);
    assert(!strcmp(mkdir_path[0], "/private/var/mobile/Library/Prototyping"));
    assert(!strcmp(mkdir_path[1], "/private/var/mobile/Library/Prototyping/Settings"));
    assert(!strcmp(published_final, "/private/var/mobile/Library/Prototyping/Settings/SpringBoard-Reachability.settings"));
    assert(!strcmp(published_staging, "/private/var/mobile/Library/Prototyping/Settings/.b2l-SpringBoard-Reachability.settings"));
    assert(published_mode == 0644 && published_bytes == sizeof(b2l_reachability_archive));
    assert(!memcmp(published, b2l_reachability_archive, sizeof(b2l_reachability_archive)));

    /* Explicitly off: nothing is touched. */
    reset(); boot_arg = "0"; b2l_reachability_seed(0);
    assert(!mkdir_calls && !publish_calls && !syncs);

    /* Present is success, like the keyboard cache helper. */
    reset(); mkdir_error[0] = EEXIST; mkdir_error[1] = EEXIST;
    b2l_reachability_seed(0);
    assert(mkdir_calls == 2 && publish_calls == 1 && syncs == 1);

    /* Any failure stops before publishing/syncing. */
    reset(); mkdir_error[0] = EACCES; b2l_reachability_seed(0);
    assert(mkdir_calls == 1 && !publish_calls && !syncs);
    reset(); mkdir_error[1] = ENOTDIR; b2l_reachability_seed(0);
    assert(mkdir_calls == 2 && !publish_calls && !syncs);
    reset(); publish_error = EIO; b2l_reachability_seed(0);
    assert(publish_calls == 1 && !syncs);
    reset(); sync_error = EIO; b2l_reachability_seed(0);
    assert(publish_calls == 1 && syncs == 1);
    puts("actual Reachability seeder: payload/paths/off/failure handling PASS");
    return 0;
}
'''

prelude = '#include <stdbool.h>\n' + defines + stubs + 'static const unsigned char b2l_reachability_archive[]' + body[body.index('='):]
code = prelude + main

with tempfile.TemporaryDirectory(prefix='b2l-reach-test-') as td:
    p = Path(td)
    src = p / 'reach.c'
    src.write_text(code)
    env = {'PATH': '/usr/bin:/bin'}
    subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', str(src), '-o', str(p / 'reach')],
                   check=True, env=env)
    subprocess.run([str(p / 'reach')], check=True, env=env)
