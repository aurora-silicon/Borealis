/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "aic1_csrt_table.h"
#include "aic1_platform.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    struct ntasi_aic1_csrt_v1 payload = ntasi_aic1_t8103_m1_fixture();
    uint8_t table[NTASI_AIC1_CSRT_TABLE_SIZE];
    size_t table_length;
    FILE *file;

    if (argc != 2) {
        fprintf(stderr, "usage: %s OUTPUT.bin\n", argv[0]);
        return EXIT_FAILURE;
    }
    if (ntasi_aic1_csrt_build(table, sizeof(table), &payload,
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
    printf("wrote %zu-byte T8103 AIC1 CSRT to %s\n", table_length, argv[1]);
    return EXIT_SUCCESS;
}
