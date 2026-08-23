/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_IOMFB_MODE_CORE_H
#define ASI_APPLE_DISPLAY_IOMFB_MODE_CORE_H

#include <stdbool.h>
#include <stdint.h>

#include "../AppleDcp/AppleDcpIomfbCore.h"

/* Asahi waits 8 seconds for DCP's internal modeset timeout, plus 500 ms for
 * the completion callback to arrive. */
#define ASI_DISP_IOMFB_MODESET_DEADLINE_US UINT64_C(8500000)

enum asi_disp_iomfb_mode_status {
    ASI_DISP_IOMFB_MODE_OK = 0,
    ASI_DISP_IOMFB_MODE_ERR_ARGUMENT = -1,
    ASI_DISP_IOMFB_MODE_ERR_NOT_FOUND = -2,
    ASI_DISP_IOMFB_MODE_ERR_RANGE = -3,
};

/* Select the exact DCP catalog member used for A412.  Fixed120Requested is a
 * strict gate: false selects 60 Hz, true selects 120 Hz.  The caller's output
 * remains untouched on failure. */
int asi_disp_iomfb_mode_select(
    const struct asi_dcp_iomfb_timing_catalog *catalog,
    bool fixed120_requested, uint32_t width, uint32_t height,
    struct asi_dcp_iomfb_timing_mode *selected);

#endif
