/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef FB_H
#define FB_H

#include "types.h"

#define FB_DEPTH_MASK        0xff
#define FB_DEPTH_FLAG_RETINA 0x10000

typedef struct {
    u32 *ptr;   /* pointer to the start of the framebuffer */
    u32 *hwptr; /* pointer to the start of the real framebuffer */
    u32 stride; /* framebuffer stride divided by four (i.e. stride in pixels) */
    u32 depth;  /* framebuffer depth (i.e. bits per pixel) */
    u32 width;  /* width of the framebuffer in pixels */
    u32 height; /* height of the framebuffer in pixels */
    u32 size;   /* size of the framebuffer in bytes */
} fb_t;

typedef struct {
    u8 r;
    u8 g;
    u8 b;
} rgb_t;

typedef enum {
    PIX_FMT_XRGB,
    PIX_FMT_XBGR,
} pix_fmt_t;

extern fb_t fb;

static inline rgb_t int2rgb(u32 c)
{
    return (rgb_t){c >> 16, c >> 8, c};
}

/*
 * SiliconNT: the console from the entry of m1n1 on, before there are a heap and page tables:
 * what is printed is drawn on the framebuffer itself, next to what iBoot has drawn. Until
 * mmu_init(); fb_reinit() goes on from there.
 */
void fb_init_early(void);
void fb_init(bool clear);
/*
 * SiliconNT: the console once more after fb_shutdown(), for the hypervisor to show why it has
 * stopped its guest when there is no host (src/hv/hv_stop.c). Nothing is taken from the heap,
 * which may have no room left by then: what is printed is drawn on the framebuffer itself,
 * which is slower. The screen is cleared. Returns false if the framebuffer has not been mapped
 * since m1n1 started (fb_reinit()).
 */
bool fb_init_unbuffered(void);
void fb_shutdown(bool restore_logo);
/*
 * SiliconNT: the console on the framebuffer that cur_boot_args has now, with all that the
 * console buffer still holds. The rest of the screen stays as it is, and the logo is taken from
 * it again (fb_boot_logo()). Whoever changes the picture or the format of the framebuffer in
 * place calls fb_erase_and_pause_console() first: what is on the screen until then is written
 * back here otherwise. Nothing if there is no console.
 */
void fb_reinit(void);
/* Takes the text off the screen and stops printing to it, until fb_reinit() prints it all again */
void fb_erase_and_pause_console(void);
void fb_update(void);
void fb_set_active(bool active);

void fb_blit(u32 x, u32 y, u32 w, u32 h, void *data, u32 stride, pix_fmt_t format);
void fb_unblit(u32 x, u32 y, u32 w, u32 h, void *data, u32 stride);
void fb_fill(u32 x, u32 y, u32 w, u32 h, rgb_t color);
void fb_clear(rgb_t color);
void fb_clear_direct(void);
/*
 * SiliconNT: what is on the framebuffer, drawn with 10 bits per color, becomes the same picture
 * with 8, in place. For display_set_bgra(), so that what iBoot has drawn stays on the screen.
 */
void fb_convert_direct(void);

/*
 * SiliconNT: what iBoot has drawn, its logo, as the last fb_reinit() found it on the screen
 * without the text of the console: the smallest rectangle that holds every pixel that is not
 * black, unless that is half the screen or more in either direction. The firmware draws it again
 * where it was and hands it to Windows (SiliconNT docs/design/display.md).
 */
#define FB_BOOT_LOGO_VERSION 1
struct fb_boot_logo {
    u32 version;
    u32 x; /* of its top left corner on the screen */
    u32 y;
    u32 width;
    u32 height;
    u32 pixels[]; /* width * height, row after row: blue, green, red, 0, a byte each */
};
/*
 * Writes it to dest, unless dest is NULL. Returns its size in bytes: 0 if the screen was black
 * or there is none.
 */
u64 fb_boot_logo(struct fb_boot_logo *dest);

void fb_display_logo(void);
void fb_restore_logo(void);
void fb_improve_logo(void);

void fb_console_scroll(u32 n);
void fb_console_reserve_lines(u32 n);
ssize_t fb_console_write(const char *bfr, size_t len);

#endif
