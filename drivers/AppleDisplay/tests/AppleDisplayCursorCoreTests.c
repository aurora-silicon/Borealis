/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayCursorCore.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        failures++;
    }
}

static void test_copy(void)
{
    uint8_t source[2 * 12] = {
        1, 2, 3, 4, 5, 6, 7, 8, 0xee, 0xee, 0xee, 0xee,
        9, 10, 11, 12, 13, 14, 15, 16, 0xdd, 0xdd, 0xdd, 0xdd,
    };
    uint8_t target[ASI_DISP_CURSOR_BUFFER_SIZE];
    struct asi_disp_cursor_shape shape;

    memset(target, 0xcc, sizeof(target));
    check(asi_disp_cursor_copy_argb(source, 2, 2, 12, 1, 0,
                                    target, sizeof(target), &shape) ==
              ASI_DISP_CURSOR_OK,
          "padded ARGB cursor copies");
    check(shape.width == 2 && shape.height == 2 && shape.stride == 8 &&
              shape.x_hot == 1 && shape.y_hot == 0,
          "shape metadata is canonical");
    check(memcmp(target, source, 8) == 0 &&
              memcmp(target + 8, source + 12, 8) == 0,
          "pitch padding is removed without pixel conversion");
    check(target[16] == 0, "unused persistent cursor page is cleared");

    check(asi_disp_cursor_copy_argb(source, 65, 1, 260, 0, 0,
                                    target, sizeof(target), &shape) ==
              ASI_DISP_CURSOR_ERR_RANGE,
          "oversized cursor is rejected");
    check(asi_disp_cursor_copy_argb(source, 2, 2, 7, 0, 0,
                                    target, sizeof(target), &shape) ==
              ASI_DISP_CURSOR_ERR_RANGE,
          "short source pitch is rejected");
    check(asi_disp_cursor_copy_argb(source, 2, 2, 8, 2, 0,
                                    target, sizeof(target), &shape) ==
              ASI_DISP_CURSOR_ERR_RANGE,
          "hotspot outside shape is rejected");
}

static void test_clip(void)
{
    const struct asi_disp_cursor_shape shape = {16, 12, 64, 3, 4};
    struct asi_disp_cursor_rects rects;

    check(asi_disp_cursor_clip(&shape, 10, 20, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && rects.visible &&
              rects.src_x == 0 && rects.src_y == 0 &&
              rects.dst_x == 10 && rects.dst_y == 20 &&
              rects.width == 16 && rects.height == 12,
          "onscreen cursor is unchanged");
    check(asi_disp_cursor_clip(&shape, -5, -7, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && rects.visible &&
              rects.src_x == 5 && rects.src_y == 7 &&
              rects.dst_x == 0 && rects.dst_y == 0 &&
              rects.width == 11 && rects.height == 5,
          "negative cursor position crops source and clamps destination");
    check(asi_disp_cursor_clip(&shape, 95, 75, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && rects.visible &&
              rects.width == 5 && rects.height == 5,
          "bottom-right cursor clips to the panel");
    check(asi_disp_cursor_clip(&shape, -16, 0, 100, 80, &rects) ==
              ASI_DISP_CURSOR_OK && !rects.visible,
          "fully offscreen cursor is hidden");
}

int main(void)
{
    test_copy();
    test_clip();
    if (failures != 0)
        return 1;
    puts("AppleDisplayCursorCoreTests: all tests passed");
    return 0;
}
