/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Replay real J813 MTP frames through the DEPLOYED translate path.
 *
 * This links the actual AppleTrackpadPrecision.c the driver ships, so whatever
 * it prints is what the driver would have submitted to VHF for those bytes.
 * It answers the one question a telemetry counter never can: when input is
 * dead with reports submitted, was the device sending empty frames, or good
 * frames this driver mis-parses?
 *
 *   cc -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror -I.. \
 *      ../AppleTrackpadPrecision.c ../AppleHidReport.c MtpFrameReplay.c \
 *      -o /tmp/mtp-replay
 *   /tmp/mtp-replay ../../AppleMtpHid/j813-mt-frames.txt contacts v
 *   /tmp/mtp-replay ../../AppleMtpHid/j813-mt-frames.txt mouse v
 *
 * Input is one hex frame per line.  Two sources:
 *   - drivers/AppleMtpHid/j813-mt-frames.txt, 1497 frames captured on bare
 *     metal on 2026-08-11 (the known-good oracle), and
 *   - the raw wire frames in the v5 telemetry page, printed by
 *     tools/decode-apple-mtp-hid-telemetry.py under "raw wire frames".
 *
 * Measured against the bare-metal oracle on 2026-08-14: 1497/1497 translate,
 * 1451 carry a non-zero contact count, 1168 produce non-zero mouse motion.
 * So layout, translation and mouse synthesis are all correct on REAL frames --
 * if a hardware capture replays as empty here, the device sent empty frames.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "AppleTrackpadPrecision.h"

#define MAXFRAME 512

static int hexnib(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int main(int argc, char **argv)
{
    char line[4096];
    uint8_t frame[MAXFRAME];
    uint8_t precision[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    uint8_t mouse[APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_LENGTH];
    APPLE_TRACKPAD_PRECISION_STATE state;
    FILE *fh = stdin;
    unsigned long total = 0, xlated = 0, failed = 0;
    unsigned long nonzero_contacts = 0, mouse_motion = 0;
    unsigned long tick = 0;
    int mouseMode = (argc > 2 && strcmp(argv[2], "mouse") == 0);
    int verbose = (argc > 3);

    if (argc > 1 && strcmp(argv[1], "-") != 0) {
        fh = fopen(argv[1], "r");
        if (!fh) { perror("open"); return 2; }
    }

    /*
     * MUST be Reset, never memset: a zeroed state has SurfaceEnabled = 0 and
     * then every contact is silently dropped, which fakes the exact J813
     * symptom (reports submitted, cursor frozen).
     */
    AppleTrackpadPrecisionReset(&state);
    /* Mode 3 = multitouch (contacts); 0 = mouse collection. */
    {
        uint8_t mode[2];
        mode[0] = APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID;
        mode[1] = mouseMode ? 0u : 3u;
        AppleTrackpadPrecisionSetFeature(&state, mode[0], mode, sizeof(mode));
    }

    while (fgets(line, sizeof(line), fh)) {
        size_t n = 0, i;
        size_t len = strlen(line);

        while (len && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = 0;
        if (len < 2 || (len % 2)) continue;
        for (i = 0; i + 1 < len && n < MAXFRAME; i += 2) {
            int hi = hexnib(line[i]), lo = hexnib(line[i+1]);
            if (hi < 0 || lo < 0) { n = 0; break; }
            frame[n++] = (uint8_t)((hi << 4) | lo);
        }
        if (n < 38) continue;
        total++;
        tick += 80; /* ~8 ms between frames, in 100us units */

        if (AppleTrackpadPrecisionTranslateMtp(
                &state, frame, n, (uint16_t)tick, precision) !=
            AppleTrackpadPrecisionSuccess) {
            failed++;
            continue;
        }
        xlated++;
        if (precision[48] != 0u) nonzero_contacts++;

        if (mouseMode) {
            if (AppleTrackpadPrecisionBuildMouseReport(
                    &state, precision, mouse) == AppleTrackpadPrecisionSuccess) {
                if (mouse[2] || mouse[3]) mouse_motion++;
                if (verbose && total <= 12)
                    printf("  frame %3lu len=%2zu -> mouse dx=%4d dy=%4d\n",
                           total, n, (int)(int8_t)mouse[2], (int)(int8_t)mouse[3]);
            }
        } else if (verbose && total <= 12) {
            /*
             * Contact 0: X at report+6, Y at report+8, little-endian; stride 9
             * (contact 1 is at +15/+17).  Verified against
             * tests/AppleTrackpadPrecisionTests.c:184-186 -- do not guess these.
             */
            int x = precision[6] | (precision[7] << 8);
            int y = precision[8] | (precision[9] << 8);
            printf("  frame %3lu len=%2zu -> contacts=%u  c0 x=%5d y=%5d\n",
                   total, n, precision[48], x, y);
        }
    }

    printf("mode              : %s\n", mouseMode ? "mouse (0)" : "multitouch (3)");
    printf("frames read       : %lu\n", total);
    printf("translated OK     : %lu\n", xlated);
    printf("translate failed  : %lu\n", failed);
    printf("contacts != 0     : %lu\n", nonzero_contacts);
    if (mouseMode)
        printf("mouse w/ motion   : %lu\n", mouse_motion);
    return 0;
}
