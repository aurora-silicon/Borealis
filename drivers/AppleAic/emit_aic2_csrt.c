/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "aic2_csrt_table.h"
#include "aic2_platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    struct ntasi_aic2_csrt_v1 payload;
    struct ntasi_aic2_csrt_alias_entry_v1 aliases[NTASI_AIC2_CSRT_ALIAS_MAX_COUNT];
    size_t alias_count = 0;
    uint8_t table[NTASI_AIC2_CSRT_TABLE_MAX_SIZE];
    size_t table_length;
    FILE *file;

    if (argc != 3) {
        fprintf(stderr,
                "usage: %s {j316s|m2-pro|m2-pro-media|m2-pro-gpu|"
                "m2-pro-media-gpu} OUTPUT.bin\n",
                argv[0]);
        return EXIT_FAILURE;
    }
    if (strcmp(argv[1], "j316s") == 0) {
        payload = ntasi_aic2_t6000_j316s_fixture();
    } else if (strcmp(argv[1], "m2-pro") == 0) {
        payload = ntasi_aic2_t6020_m2_pro_fixture();
        /*
         * The fixed-device GSIV aliases are specific to this profile: Mu
         * publishes the two xHCI controllers and ANS as low GSIVs 37/39 and
         * 38 while their real AIC lines are 1274/1292 and 1832.  j316s has no
         * such firmware/DSDT contract, so its
         * CSRT stays alias-free and byte-for-byte what it has always been --
         * this is also what the QEMU harness boots against.
         */
        alias_count = ntasi_aic2_t6020_m2_pro_aliases(
            aliases, NTASI_AIC2_CSRT_ALIAS_MAX_COUNT);
    } else if (strcmp(argv[1], "m2-pro-media") == 0) {
        /*
         * The media profile's CSRT: the same four fixed aliases plus the five
         * MCA audio translations (40->1218, 41->1211, 42->1213, 43->1221,
         * 45->1231).  The AOP microphone array and the ISP camera are absent on
         * purpose -- their lines are below the carrier's 1019 limit and are
         * published directly, identity mapped, needing no entry here.
         *
         * This is a SEPARATE artifact so that a Mu build without the media
         * feature flag keeps the ordinary "m2-pro" CSRT byte-for-byte, rather
         * than merely behaving as if nothing changed.
         */
        payload = ntasi_aic2_t6020_m2_pro_fixture();
        alias_count = ntasi_aic2_t6020_m2_pro_media_aliases(
            aliases, NTASI_AIC2_CSRT_ALIAS_MAX_COUNT);
        if (alias_count != NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT) {
            fputs("refusing to emit a malformed media alias set\n", stderr);
            return EXIT_FAILURE;
        }
    } else if (strcmp(argv[1], "m2-pro-gpu") == 0) {
        /*
         * The GPU profile's CSRT: the same four fixed aliases plus the AGX
         * ASC mailbox (46 -> 1146).  Physical line 1146 is /arm-io/gfx-asc's
         * interrupts[2] in the pinned live ADT and is above the carrier's 1019
         * limit, so it cannot be published directly.
         *
         * PUBLISHED 46, NOT 40: 40 is the media profile's admac-sio, and the
         * two features must be selectable together.  See the AGX alias comment
         * in aic2_platform.h for the full rationale and the freeness proof.
         */
        payload = ntasi_aic2_t6020_m2_pro_fixture();
        alias_count = ntasi_aic2_t6020_m2_pro_gpu_aliases(
            aliases, NTASI_AIC2_CSRT_ALIAS_MAX_COUNT);
        if (alias_count != NTASI_AIC2_T6020_GPU_ALIAS_COUNT) {
            fputs("refusing to emit a malformed GPU alias set\n", stderr);
            return EXIT_FAILURE;
        }
    } else if (strcmp(argv[1], "m2-pro-media-gpu") == 0) {
        /*
         * Both features at once: the nine media aliases plus the AGX mailbox.
         * This variant is why the AGX alias moved off 40 -- it is the table a
         * baseline carrying ANS, wireless, media and GPU together needs, and it
         * could not exist while one published number meant two physical lines.
         */
        payload = ntasi_aic2_t6020_m2_pro_fixture();
        alias_count = ntasi_aic2_t6020_m2_pro_media_gpu_aliases(
            aliases, NTASI_AIC2_CSRT_ALIAS_MAX_COUNT);
        if (alias_count != NTASI_AIC2_T6020_MEDIA_GPU_ALIAS_COUNT) {
            fputs("refusing to emit a malformed media+GPU alias set\n", stderr);
            return EXIT_FAILURE;
        }
    } else {
        fprintf(stderr, "unknown AIC2 profile: %s\n", argv[1]);
        return EXIT_FAILURE;
    }
    if (ntasi_aic2_csrt_build_with_aliases(table, sizeof(table), &payload,
                                           aliases, alias_count,
                                           &table_length) != NTASI_CSRT_OK) {
        fputs("failed to build AIC2 CSRT\n", stderr);
        return EXIT_FAILURE;
    }
    file = fopen(argv[2], "wb");
    if (file == NULL || fwrite(table, 1, table_length, file) != table_length ||
        fclose(file) != 0) {
        perror(argv[2]);
        return EXIT_FAILURE;
    }
    printf("wrote %zu-byte %s AIC2 CSRT (%zu alias(es)) to %s\n",
           table_length, argv[1], alias_count, argv[2]);
    return EXIT_SUCCESS;
}
