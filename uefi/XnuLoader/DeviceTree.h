/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef B2L_DEVICE_TREE_H
#define B2L_DEVICE_TREE_H
#include "BootArgs.h"
#include "BootMetadata.h"
#include "b2l_ram_ranges.h"
/* rel/xnu-12377 prng_random requires this full bootloader seed length. */
#define B2L_SEED_BYTES 256U
struct b2l_dt_config {
    b2l_u64 memory_base, memory_size, mpidr;
    struct b2l_ram_range ram[B2L_RAM_MAX_RANGES];
    unsigned ram_count;
    b2l_u64 native_cache_base, native_cache_size;
    b2l_u64 secondary_base, secondary_size;
    /* The Wi-Fi firmware block staged below top_of_kernel_data; size 0: none. */
    b2l_u64 wifi_fw_base, wifi_fw_size;
    b2l_u64 touch_status[24];
    b2l_u32 counter_frequency;
    b2l_u32 boot_ufs_lun, has_boot_ufs_lun;
    /* 512-byte blocks of the SD card that firmware left running; 0: none. */
    b2l_u64 sd_blocks;
    /* The firmware board library's own record of the slot bring-up, passed
     * through unchanged for the kernel log; has_sd_report: 0 if absent. */
    unsigned char sd_report[64];
    b2l_u32 has_sd_report;
    unsigned char random_seed[B2L_SEED_BYTES];
    unsigned char wifi_mac[B2L_WIFI_MAC_BYTES];
    b2l_u32 has_wifi_mac;
    /* UTC seconds at handoff, read from the PMIC RTC; 0: no usable clock. */
    b2l_u64 boot_time;
    b2l_u32 has_boot_time;
    struct b2l_boot_video video;
};
/* Apple flattened device tree: native little endian, property names 32 bytes,
 * lengths and node counts 32 bits, property contents padded to four bytes.
 * /chosen explicitly reports kernel-ctrr-to-be-enabled as a 32-bit zero.
 * Includes the mandatory /chosen/memory-map and /defaults containers without
 * fabricating trust-cache, auxiliary-kernel or protected I/O memory ranges. */
int b2l_build_device_tree(void *buffer, b2l_size capacity,
                         const struct b2l_dt_config *config, b2l_size *used);
#endif
