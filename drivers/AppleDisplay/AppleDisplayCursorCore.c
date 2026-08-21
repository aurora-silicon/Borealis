/* SPDX-License-Identifier: MIT */
#include "AppleDisplayCursorCore.h"

#include <string.h>

int asi_disp_cursor_copy_argb(
    const void *pixels, uint32_t width, uint32_t height, uint32_t pitch,
    uint32_t x_hot, uint32_t y_hot, void *dst, size_t dst_capacity,
    struct asi_disp_cursor_shape *out_shape)
{
    const uint8_t *source = (const uint8_t *)pixels;
    uint8_t *target = (uint8_t *)dst;
    uint32_t row_bytes;
    uint32_t row;

    if (pixels == NULL || dst == NULL || out_shape == NULL)
        return ASI_DISP_CURSOR_ERR_ARGUMENT;
    if (width == 0 || height == 0 ||
        width > ASI_DISP_CURSOR_MAX_WIDTH ||
        height > ASI_DISP_CURSOR_MAX_HEIGHT ||
        x_hot >= width || y_hot >= height) {
        return ASI_DISP_CURSOR_ERR_RANGE;
    }
    row_bytes = width * ASI_DISP_CURSOR_BYTES_PER_PIXEL;
    if (pitch < row_bytes ||
        (size_t)row_bytes * height > dst_capacity) {
        return ASI_DISP_CURSOR_ERR_RANGE;
    }

    memset(target, 0, dst_capacity);
    for (row = 0; row < height; row++) {
        memcpy(target + (size_t)row * row_bytes,
               source + (size_t)row * pitch, row_bytes);
    }
    out_shape->width = width;
    out_shape->height = height;
    out_shape->stride = row_bytes;
    out_shape->x_hot = x_hot;
    out_shape->y_hot = y_hot;
    return ASI_DISP_CURSOR_OK;
}

int asi_disp_cursor_clip(
    const struct asi_disp_cursor_shape *shape, int32_t x, int32_t y,
    uint32_t display_width, uint32_t display_height,
    struct asi_disp_cursor_rects *out_rects)
{
    int64_t left;
    int64_t top;
    int64_t right;
    int64_t bottom;
    int64_t clipped_left;
    int64_t clipped_top;
    int64_t clipped_right;
    int64_t clipped_bottom;

    if (shape == NULL || out_rects == NULL ||
        shape->width == 0 || shape->height == 0 ||
        shape->width > ASI_DISP_CURSOR_MAX_WIDTH ||
        shape->height > ASI_DISP_CURSOR_MAX_HEIGHT ||
        shape->stride != shape->width * ASI_DISP_CURSOR_BYTES_PER_PIXEL ||
        display_width == 0 || display_height == 0) {
        return ASI_DISP_CURSOR_ERR_ARGUMENT;
    }
    memset(out_rects, 0, sizeof(*out_rects));
    left = x;
    top = y;
    right = left + shape->width;
    bottom = top + shape->height;
    clipped_left = left < 0 ? 0 : left;
    clipped_top = top < 0 ? 0 : top;
    clipped_right = right > display_width ? display_width : right;
    clipped_bottom = bottom > display_height ? display_height : bottom;
    if (clipped_left >= clipped_right || clipped_top >= clipped_bottom)
        return ASI_DISP_CURSOR_OK;

    out_rects->src_x = (uint32_t)(clipped_left - left);
    out_rects->src_y = (uint32_t)(clipped_top - top);
    out_rects->dst_x = (uint32_t)clipped_left;
    out_rects->dst_y = (uint32_t)clipped_top;
    out_rects->width = (uint32_t)(clipped_right - clipped_left);
    out_rects->height = (uint32_t)(clipped_bottom - clipped_top);
    out_rects->visible = 1;
    return ASI_DISP_CURSOR_OK;
}
