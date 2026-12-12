/* SPDX-License-Identifier: BSD-2-Clause
 * Enable Reachability above the MobileGestalt cache.
 *
 * +[SBReachabilityManager reachabilitySupported] asks MobileGestalt for
 * UIReachability.  This port's regenerated cache has no such answer, so the
 * capability stays off and SpringBoard never installs the bottom-edge swipe
 * or shows Settings > Accessibility > Touch > Reachability (docs/reachability.md).
 * The getter ORs in [SBReachabilityDomain rootSettings].allowOnAllDevices,
 * whose default is NO; that value only comes from the domain's PrototypeTools
 * archive.  The archive is read by SpringBoard from the mobile user's home at
 * ~/Library/Prototyping/Settings/<domainID>.settings.
 *
 * The root is a normal writable HFS volume, so publish the archive through
 * VFS after journal replay, exactly like the other seeded userspace files.
 * It is a plain plist dictionary, the shape +[PTSettings
 * emptyArchiveForSettingsClassName:] produces: _internal_class names the
 * settings class, and the remaining entries are the values to apply.
 *
 * The file is written once and then only verified: an existing file must
 * match, like every other seeded file.  A failure is logged and never stops
 * the boot.  Disable with boot argument b2l_reachability=0.
 */
#ifndef B2L_REACHABILITY_SEED_H
#define B2L_REACHABILITY_SEED_H
#define B2L_REACHABILITY_DIRECTORY "/private/var/mobile/Library/Prototyping/Settings"
#define B2L_REACHABILITY_SETTINGS  B2L_REACHABILITY_DIRECTORY "/SpringBoard-Reachability.settings"
#define B2L_REACHABILITY_STAGING   B2L_REACHABILITY_DIRECTORY "/.b2l-SpringBoard-Reachability.settings"
/* Binary plist: {"_internal_class": "SBReachabilitySettings",
 *                "allowOnAllDevices": true} */
static const unsigned char b2l_reachability_archive[] = {
	0x62,0x70,0x6c,0x69,0x73,0x74,0x30,0x30,0xd2,0x01,0x02,0x03,
	0x04,0x5f,0x10,0x0f,0x5f,0x69,0x6e,0x74,0x65,0x72,0x6e,0x61,
	0x6c,0x5f,0x63,0x6c,0x61,0x73,0x73,0x5f,0x10,0x11,0x61,0x6c,
	0x6c,0x6f,0x77,0x4f,0x6e,0x41,0x6c,0x6c,0x44,0x65,0x76,0x69,
	0x63,0x65,0x73,0x5f,0x10,0x16,0x53,0x42,0x52,0x65,0x61,0x63,
	0x68,0x61,0x62,0x69,0x6c,0x69,0x74,0x79,0x53,0x65,0x74,0x74,
	0x69,0x6e,0x67,0x73,0x09,0x08,0x0d,0x1f,0x33,0x4c,0x00,0x00,
	0x00,0x00,0x00,0x00,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,
	0x00,0x05,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
	0x00,0x00,0x00,0x00,0x00,0x4d,
};
static void b2l_reachability_seed(vfs_context_t ctx)
{
	int enabled = 1;
	PE_parse_boot_argn("b2l_reachability", &enabled, sizeof(enabled));
	if (enabled != 1) {
		printf("B2L REACH: disabled by boot argument\n");
		return;
	}
	int error = b2l_user_directory("/private/var/mobile/Library/Prototyping",
	    B2L_MOBILE_ID, B2L_MOBILE_ID, ctx);
	if (error == EEXIST)
		error = 0;
	if (!error) {
		error = b2l_user_directory(B2L_REACHABILITY_DIRECTORY,
		    B2L_MOBILE_ID, B2L_MOBILE_ID, ctx);
		if (error == EEXIST)
			error = 0;
	}
	if (!error)
		error = b2l_apps_publish(B2L_REACHABILITY_SETTINGS, B2L_REACHABILITY_STAGING,
		    b2l_reachability_archive, sizeof(b2l_reachability_archive), 0644, ctx);
	if (!error)
		error = VFS_SYNC(vnode_mount(rootvnode), MNT_WAIT, ctx);
	printf("B2L REACH: SpringBoard-Reachability settings publication error=%d bytes=%lu\n",
	    error, (unsigned long)sizeof(b2l_reachability_archive));
}
#endif
