/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef SELFBOOT_H
#define SELFBOOT_H

#include "hv.h"
#include "types.h"
#include "xnuboot.h"

/*
 * Starting the SiliconNT firmware from files of the internal SSD, without a host: the part
 * that is arithmetic and checks. It says where things go in guest memory and what the
 * firmware is handed, the way siliconnt/firmware/run_firmware.py does it on the host:
 *
 *   phys_base             start of guest RAM
 *   phys_base + 32 MB     Apple device tree, with the tables and the boot disk in
 *                         /chosen/memory-map
 *   next 2 MB boundary    the firmware image, entered at its first byte
 *   after the image       Apple boot arguments, one 16 KB page
 *   next page             the table of AIC lines and SPIs (hv_aicmap()), one 16 KB page
 *   next page             the table of the MPIDRs of the cores (hv_cpumap()), one 16 KB page
 *   next page             what iBoot has drawn on the screen (fb_boot_logo()), if anything
 *   next page             the UUID of the partition SILICONNT, one 16 KB page
 *   next page             the file with the UEFI variables, 2 MB, whether it was read or not
 *   next 2 MB boundary    the boot disk image
 *   ...
 *   mem_top - 128 MB      the firmware's own work area
 *   mem_top               end of guest RAM
 *
 * Every function that returns an int returns 0, or -1 after printing what is wrong.
 */

#define SELFBOOT_PAGE 0x4000UL
/* The guest's own data starts this far above the start of guest RAM */
#define SELFBOOT_GUEST_GAP (32UL << 20)
/* A multiple of every alignment the modules of the image ask for */
#define SELFBOOT_IMAGE_ALIGN   0x200000UL
#define SELFBOOT_BOOTARGS_SIZE SELFBOOT_PAGE
#define SELFBOOT_AICMAP_SIZE   SELFBOOT_PAGE
#define SELFBOOT_CPUMAP_SIZE   SELFBOOT_PAGE
#define SELFBOOT_PART_SIZE     SELFBOOT_PAGE
/* The file with the UEFI variables: two slots, each read by itself */
#define SELFBOOT_VARS_SLOT  0x100000UL
#define SELFBOOT_VARS_SLOTS 2
#define SELFBOOT_VARS_SIZE  (SELFBOOT_VARS_SLOTS * SELFBOOT_VARS_SLOT)
#define SELFBOOT_DISK_ALIGN    0x200000UL
/* The firmware's pages: it reserves exactly the pages the disk lies in */
#define SELFBOOT_DISK_PAGE 0x1000UL
/* PcdSystemMemoryUefiRegionSize of the firmware: it keeps the top of RAM for itself */
#define SELFBOOT_UEFI_REGION 0x8000000UL

/*
 * What the firmware gets as the UUID of the partition SILICONNT: the 16 bytes the GPT has for it
 * (UniquePartitionGUID of its entry), which is an EFI_GUID in memory: the first three fields
 * little endian, the last eight bytes in the order they are written in. The firmware compares
 * them with a GPT, or with the signature in the device path of a partition, as they are.
 */
#define SELFBOOT_PART_UUID_SIZE 16

struct selfboot_layout {
    u64 phys_base; /* guest RAM */
    u64 mem_top;
    u64 adt_base;
    u64 adt_size;
    u64 image_base;
    u64 image_size;
    u64 bootargs;
    u64 aicmap;
    u64 aicmap_size; /* the bytes of the table in it: 0 until it is written */
    u64 cpumap;
    u64 cpumap_size; /* the same */
    u64 logo;
    u64 logo_size; /* in bytes: 0 if the screen was black */
    u64 part_uuid;
    u64 part_uuid_size; /* in bytes: 0 if a host has not said which partition it is */
    u64 vars;
    u64 vars_size; /* in bytes: 0 if there is no such file, or neither slot could be read */
    u64 disk_base;
    u64 disk_size;
    u64 top; /* top_of_kernel_data: where what was put here ends */
    u64 uefi_base;
};

/*
 * Guest RAM from phys_base to the end of the memory `ba` describes. Sets everything that
 * does not depend on the two files, and checks, before anything is written, that the
 * framebuffer and what iBoot listed in /chosen/memory-map of the device tree keep clear of
 * where the device tree, the files and the firmware's work area go. logo_size is what
 * fb_boot_logo() returns.
 */
int selfboot_layout_init(struct selfboot_layout *l, u64 phys_base, const struct boot_args *ba,
                         u64 logo_size);

/*
 * How much m1n1 keeps for itself between where its heap ends and guest RAM, for the
 * hypervisor (SiliconNT docs/design/self-boot.md, "m1n1 自己装载"): the shadow pages of execution
 * tracking (XT_MAX_PAGES pages of XT_PAGE, src/hv/hv_xtrack.c), a stage 2 table of 4 KB for
 * every 2 MB of memory, and room for the rest. mem_size is all the memory there is,
 * mem_size_actual of the boot arguments. run_firmware.py keeps the same for ProxyUtils.
 */
#define SELFBOOT_SHADOW_PAGES (32UL << 20)
#define SELFBOOT_HEAP_SPARE   (16UL << 20)
u64 selfboot_m1n1_heap(u64 mem_size);

/* The most bytes the firmware image may have: the size of the buffer to read it into */
u64 selfboot_image_room(const struct selfboot_layout *l);
/*
 * The image, read to image_base, has this size: sets bootargs, aicmap, cpumap, logo, part_uuid,
 * vars and disk_base
 */
int selfboot_layout_image(struct selfboot_layout *l, u64 size);

/* The same for the boot disk: valid after selfboot_layout_image(). Size 0: there is none */
u64 selfboot_disk_room(const struct selfboot_layout *l);
int selfboot_layout_disk(struct selfboot_layout *l, u64 size);

/* What the entry code of the firmware relies on in the header of the image */
int selfboot_check_image(const void *image, u64 size);
/* What the firmware needs of the boot disk to register it and to find a partition */
int selfboot_check_disk(const void *disk, u64 size);

/* The boot arguments of the guest: those of m1n1, with its memory and its device tree */
void selfboot_boot_args(struct boot_args *out, const struct boot_args *cur,
                        const struct selfboot_layout *l);

/*
 * The device tree of the guest, written to `dest` (adt_base): a copy of m1n1's, `size` bytes,
 * with DeviceTree, BootArgs, RAMDisk (if there is a boot disk), AICToGIC, SiliconNTPartition (if
 * part_uuid_size is not 0), UEFIVars (if vars_size is not 0) and, unless the screen was black,
 * BootLogo in /chosen/memory-map. m1n1's own is not changed. The table is to be written by then:
 * aicmap_size is what AICToGIC says.
 */
int selfboot_adt(void *dest, u32 size, const struct selfboot_layout *l);
/*
 * CoreMPIDR in /chosen/memory-map of that copy, once the table of the MPIDRs is written, which
 * is after hv_init(): cpumap_size is what it says.
 */
int selfboot_adt_cpumap(void *dest, const struct selfboot_layout *l);
/*
 * The node at `path` of that copy loses its name: the value of its property "name" becomes
 * zeroes, of the same length, so that the tree keeps its size and nothing in it moves, and
 * nothing that looks for the node by its path finds it. Nothing is done if m1n1's tree has no
 * such node.
 */
int selfboot_adt_unname(void *dest, const char *path);

/*
 * The rest is selfboot_run.c: the part that touches the machine. It does what the host does
 * between run_firmware.py and HV.start() of proxyclient/m1n1/hv/__init__.py.
 */

/* The files, on the FAT32 partition that the variable siliconnt=<its UUID> names */
#define SELFBOOT_IMAGE_FILE "siliconnt/firmware.fd"
#define SELFBOOT_DISK_FILE  "siliconnt/bootdisk.img"
#define SELFBOOT_VARS_FILE  "siliconnt-files/uefivars.bin"

/*
 * selfboot_files.c, in a build with CHAINLOADING: reads the files from the partition to where
 * the layout has them, and checks the image and the boot disk. The boot disk may be missing: the
 * firmware then starts without one. So may the file with the variables (selfboot_read_vars()).
 * Starting and stopping the SSD controller is the caller's.
 */
int selfboot_read_files(struct selfboot_layout *l, const char *part_uuid);

/*
 * selfboot_files.c: writes the UUID of the partition to part_uuid_dest, SELFBOOT_PART_UUID_SIZE
 * bytes, and reads the file with the UEFI variables to vars_dest. A slot that cannot be read
 * becomes zeroes there, which the firmware takes for a slot that is not valid. Returns
 * SELFBOOT_VARS_SIZE; 0 if there is no such file or neither slot could be read; or -1 if
 * part_uuid is not a UUID, or in a build without CHAINLOADING. Also for the proxy: a host has
 * m1n1 read the file with it, before the firmware is started either way. Starting and stopping
 * the SSD controller is the caller's.
 */
int selfboot_read_vars(const char *part_uuid, void *part_uuid_dest, void *vars_dest);

/*
 * For payload.c, in a build with CHAINLOADING. Reads the files from the partition into
 * guest memory, which starts selfboot_m1n1_heap() above m1n1's heap, hands the firmware what
 * it needs and enters it as the guest of the hypervisor, on the boot CPU.
 *
 * Returns -1 if the guest was not entered: m1n1 goes on to the proxy then. Returns 0 once the
 * guest has been left, which takes a host.
 */
int selfboot_run(const char *part_uuid);

/*
 * The same, for the proxy, when a host has put the two files where the layout above
 * phys_base has them: nothing is read. disk_size 0: the host has put no boot disk there.
 * part_uuid_size and vars_size say the same of what selfboot_read_vars() writes.
 * phys_base has to leave m1n1 as much above its heap as selfboot_run() does. With
 * HV_HOST_CONNECTED the port m1n1 talks to the host over, uartproxy_iodev, stays a console,
 * and what the guest writes to its UART goes there too.
 * With HV_HOST_NONE the host is not staying, and the guest runs as if m1n1 had read the files
 * itself (SiliconNT docs/findings/0068, how R37 tests a machine without a host).
 */
int selfboot_run_loaded(u64 phys_base, u64 image_size, u64 disk_size, u64 part_uuid_size,
                        u64 vars_size, enum hv_host host);

#endif
