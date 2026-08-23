/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "aic3_csrt_table.h"
#include "aic3_platform.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    struct ntasi_aic3_csrt_v1 payload = ntasi_aic3_t6050_fixture();
    uint8_t table[NTASI_AIC3_CSRT_TABLE_SIZE];
    size_t table_length;
    FILE *file;

    if (argc != 2) {
        fprintf(stderr, "usage: %s OUTPUT.bin\n", argv[0]);
        return EXIT_FAILURE;
    }
    if (ntasi_aic3_csrt_build(table, sizeof(table), &payload,
                              &table_length) != NTASI_CSRT_OK) {
        fputs("failed to build CSRT\n", stderr);
        return EXIT_FAILURE;
    }
    file = fopen(argv[1], "wb");
    if (file == NULL || fwrite(table, 1, table_length, file) != table_length ||
        fclose(file) != 0) {
        perror(argv[1]);
        return EXIT_FAILURE;
    }
    printf("wrote %zu-byte T6050 AIC3 CSRT to %s\n", table_length, argv[1]);
    return EXIT_SUCCESS;
}
