/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "vgic_acpi.h"

#include <stdio.h>
#include <stdlib.h>

static int write_file(const char *path, const uint8_t *data, size_t length)
{
    FILE *file = fopen(path, "wb");

    if (file == NULL || fwrite(data, 1, length, file) != length ||
        fclose(file) != 0) {
        perror(path);
        return -1;
    }
    printf("wrote %zu-byte T6050 table to %s\n", length, path);
    return 0;
}

int main(int argc, char **argv)
{
    struct ntasi_vgic_cpu cpus[NTASI_VGIC_T6050_J714S_NUM_CPUS];
    struct ntasi_vgic_madt_config cfg = {0};
    uint8_t madt[NTASI_MADT_TABLE_SIZE(NTASI_VGIC_T6050_J714S_NUM_CPUS)];
    uint8_t gtdt[NTASI_GTDT_TABLE_SIZE];
    size_t madt_length = 0;
    size_t gtdt_length = 0;

    if (argc != 3) {
        fprintf(stderr, "usage: %s MADT_OUTPUT.bin GTDT_OUTPUT.bin\n", argv[0]);
        return EXIT_FAILURE;
    }

    /*
     * PROVISIONAL fixture: see ntasi_vgic_t6050_j714s_fixture_cpus() in
     * vgic_acpi.h/.c. Aff2 is UNKNOWN(HW) pending a boot-log MPIDR_EL1
     * capture; do not treat this emitted MADT as firmware-ready until that
     * capture replaces the fixture.
     */
    ntasi_vgic_t6050_j714s_fixture_cpus(cpus, NTASI_VGIC_T6050_J714S_NUM_CPUS);
    cfg.num_cpus = NTASI_VGIC_T6050_J714S_NUM_CPUS;
    cfg.cpus = cpus;
    cfg.gicd_base = NTASI_VGIC_T6050_DIST_BASE;
    cfg.gicd_version = NTASI_VGIC_T6050_GICD_VERSION;
    cfg.gicr_base = NTASI_VGIC_T6050_REDIST_BASE;

    if (ntasi_vgic_madt_build(madt, sizeof(madt), &cfg, &madt_length) != NTASI_VGIC_OK) {
        fputs("failed to build MADT\n", stderr);
        return EXIT_FAILURE;
    }
    if (ntasi_vgic_gtdt_build(gtdt, sizeof(gtdt), &gtdt_length) != NTASI_VGIC_OK) {
        fputs("failed to build GTDT\n", stderr);
        return EXIT_FAILURE;
    }

    if (write_file(argv[1], madt, madt_length) != 0 ||
        write_file(argv[2], gtdt, gtdt_length) != 0)
        return EXIT_FAILURE;

    return EXIT_SUCCESS;
}
