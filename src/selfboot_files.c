/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * See selfboot.h: the two files, read from the SSD to where they go in guest memory. Only in
 * a build with CHAINLOADING, which is what has the code that reads a file.
 */

#include "../build/build_cfg.h"

#include "selfboot.h"
#include "utils.h"

#ifdef CHAINLOADING

/* rust/src/readfile.rs */
int rust_read_file(const char *part_uuid, const char *path, void *dest, size_t max_size,
                   size_t *size);

int selfboot_read_files(struct selfboot_layout *l, const char *part_uuid)
{
    size_t size;
    int ret;

    if (rust_read_file(part_uuid, SELFBOOT_IMAGE_FILE, (void *)l->image_base,
                       selfboot_image_room(l), &size) < 0 ||
        selfboot_layout_image(l, size) < 0 || selfboot_check_image((void *)l->image_base, size) < 0)
        return -1;
    printf("selfboot: " SELFBOOT_IMAGE_FILE ": 0x%lx bytes\n", size);

    /* The boot disk may be left out: the firmware then boots from the SSD */
    ret = rust_read_file(part_uuid, SELFBOOT_DISK_FILE, (void *)l->disk_base, selfboot_disk_room(l),
                         &size);
    if (ret == -2) {
        printf("selfboot: no " SELFBOOT_DISK_FILE ": the firmware starts without a boot disk\n");
        return selfboot_layout_disk(l, 0);
    }
    if (ret < 0 || selfboot_layout_disk(l, size) < 0 ||
        selfboot_check_disk((void *)l->disk_base, size) < 0)
        return -1;
    printf("selfboot: " SELFBOOT_DISK_FILE ": 0x%lx bytes\n", size);
    return 0;
}

#endif
