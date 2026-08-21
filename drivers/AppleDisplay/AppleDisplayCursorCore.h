/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_CURSOR_CORE_H
#define ASI_APPLE_DISPLAY_CURSOR_CORE_H

#include <stddef.h>
#include <stdint.h>

#define ASI_DISP_CURSOR_MAX_WIDTH 64u
#define ASI_DISP_CURSOR_MAX_HEIGHT 64u
#define ASI_DISP_CURSOR_BYTES_PER_PIXEL 4u
#define ASI_DISP_CURSOR_BUFFER_SIZE                                      \
    (ASI_DISP_CURSOR_MAX_WIDTH * ASI_DISP_CURSOR_MAX_HEIGHT *            \
     ASI_DISP_CURSOR_BYTES_PER_PIXEL)

enum asi_disp_cursor_status {
    ASI_DISP_CURSOR_OK = 0,
    ASI_DISP_CURSOR_ERR_ARGUMENT = -1,
    ASI_DISP_CURSOR_ERR_RANGE = -2,
    ASI_DISP_CURSOR_ERR_FORMAT = -3,
};

struct asi_disp_cursor_shape {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t x_hot;
    uint32_t y_hot;
};

struct asi_disp_cursor_rects {
    uint32_t src_x;
    uint32_t src_y;
    uint32_t dst_x;
    uint32_t dst_y;
    uint32_t width;
    uint32_t height;
    uint8_t visible;
};

/* Validate and tightly copy one Windows 32-bpp ARGB DIB cursor. On a
 * little-endian machine the DIB's byte order is BGRA, which is exactly the
 * linear DCP IOSurface format, so this is a row copy rather than a conversion.
 * The caller owns the source only for the duration of SetPointerShape; dst is
 * persistent, DCP-mapped storage. */
int asi_disp_cursor_copy_argb(
    const void *pixels, uint32_t width, uint32_t height, uint32_t pitch,
    uint32_t x_hot, uint32_t y_hot, void *dst, size_t dst_capacity,
    struct asi_disp_cursor_shape *out_shape);

/* Clip a cursor top-left position against the source raster. Windows already
 * applies the hotspot before SetPointerPosition; x/y are therefore the
 * top-left coordinates and must not be adjusted by x_hot/y_hot here. */
int asi_disp_cursor_clip(
    const struct asi_disp_cursor_shape *shape, int32_t x, int32_t y,
    uint32_t display_width, uint32_t display_height,
    struct asi_disp_cursor_rects *out_rects);

#endif /* ASI_APPLE_DISPLAY_CURSOR_CORE_H */
