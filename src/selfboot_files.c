/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * See selfboot.h: the files, read from the SSD to where they go in guest memory. That takes a
 * build with CHAINLOADING, which is what has the code that reads a file.
 */

#include "../build/build_cfg.h"

#include "selfboot.h"
#include "string.h"
#include "utils.h"

#ifdef CHAINLOADING

/* rust/src/readfile.rs */
int rust_read_file(const char *part_uuid, const char *path, void *dest, size_t max_size,
                   size_t *size);
int rust_read_file_part(const char *part_uuid, const char *path, u64 offset, void *dest,
                        size_t size);
int rust_uuid_to_gpt(const char *part_uuid, void *dest);

int selfboot_read_vars(const char *part_uuid, void *part_uuid_dest, void *vars_dest)
{
    int size = 0;

    if (rust_uuid_to_gpt(part_uuid, part_uuid_dest) < 0)
        return -1;

    for (int i = 0; i < SELFBOOT_VARS_SLOTS; i++) {
        u64 offset = i * SELFBOOT_VARS_SLOT;
        u8 *slot = (u8 *)vars_dest + offset;
        int ret = rust_read_file_part(part_uuid, SELFBOOT_VARS_FILE, offset, slot,
                                      SELFBOOT_VARS_SLOT);

        if (ret == -2)
            break;
        if (ret < 0) {
            printf("selfboot: " SELFBOOT_VARS_FILE ": slot %d cannot be read\n", i);
            memset(slot, 0, SELFBOOT_VARS_SLOT);
            continue;
        }
        size = SELFBOOT_VARS_SIZE;
    }
    if (size)
        printf("selfboot: " SELFBOOT_VARS_FILE ": 0x%x bytes\n", size);
    else
        printf("selfboot: no " SELFBOOT_VARS_FILE " to read: the firmware starts without its "
               "variables\n");
    return size;
}

int selfboot_read_files(struct selfboot_layout *l, const char *part_uuid)
{
    size_t size;
    int ret, vars_size;

    if (rust_read_file(part_uuid, SELFBOOT_IMAGE_FILE, (void *)l->image_base,
                       selfboot_image_room(l), &size) < 0 ||
        selfboot_layout_image(l, size) < 0 || selfboot_check_image((void *)l->image_base, size) < 0)
        return -1;
    printf("selfboot: " SELFBOOT_IMAGE_FILE ": 0x%lx bytes\n", size);

    vars_size = selfboot_read_vars(part_uuid, (void *)l->part_uuid, (void *)l->vars);
    if (vars_size < 0)
        return -1;
    l->part_uuid_size = SELFBOOT_PART_UUID_SIZE;
    l->vars_size = vars_size;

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

#else

int selfboot_read_vars(const char *part_uuid, void *part_uuid_dest, void *vars_dest)
{
    UNUSED(part_uuid);
    UNUSED(part_uuid_dest);
    UNUSED(vars_dest);
    printf("selfboot: this m1n1 was built without CHAINLOADING, it cannot read files\n");
    return -1;
}

#endif
