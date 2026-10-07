/* SPDX-License-Identifier: MIT */
/* Failure cases: wrong chip/generation/count selects a bank; holes or overlap
 * in line registration; wrong message index after graft; malformed pre-graft
 * record silently accepted; failed graft partially mutates records; regression
 * of the established T6020 partition. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../aic_msi_platform.h"

int main(void)
{
    struct ntasi_msi_profile p;
    struct ntasi_aic2_hal_line_range r[3], before[3], old[3];
    assert(!ntasi_msi_profile(2, 0x6050, 3104, &p));
    assert(!ntasi_msi_profile(3, 0x6020, 3104, &p));
    assert(!ntasi_msi_profile(3, 0x6050, 3103, &p));
    assert(!ntasi_msi_profile(3, 0x6051, 3104, &p));
    assert(ntasi_msi_profile(3, 0x6050, 3104, &p));
    assert(p.first == 1824 && p.last == 1856 && p.nr_irq == 3104);
    assert(ntasi_msi_initial(&p, 1, r, 3) == 0);
    for (unsigned line = 4; line < 3104; ++line) {
        unsigned owners = 0;
        for (unsigned i = 0; i < 3; ++i) {
            if (line < r[i].min_line || line >= r[i].max_line) continue;
            ++owners;
            assert((r[i].type == NTASI_AIC2_HAL_LINE_MSI) ==
                   (line >= 1824 && line < 1856));
            if (i == 1) {
                assert(r[i].msi_address == 0xfffff000);
                assert(r[i].msi_data + line - r[i].gsi_base == line - 1824);
            }
        }
        assert(owners == 1);
    }
    memcpy(before, r, sizeof(r));
    assert(ntasi_msi_graft(&p, r, 3, 4096, 0) != 0);
    assert(memcmp(before, r, sizeof(r)) == 0);
    r[1].msi_address++;
    memcpy(before, r, sizeof(r));
    assert(ntasi_msi_graft(&p, r, 3, 1024, 0) != 0);
    assert(memcmp(before, r, sizeof(r)) == 0);
    assert(ntasi_msi_initial(&p, 1, r, 3) == 0);
    assert(ntasi_msi_graft(&p, r, 3, 1024, 0) == 0);
    assert(r[0].min_line == 1024 && r[0].gsi_base == 1024);
    for (unsigned i = 0; i < 3; ++i) assert(r[i].controller_id == 0);
    assert(r[1].gsi_base == 1824 && r[1].msi_data == 0);
    assert(ntasi_msi_profile(2, 0x6020, 1961, &p));
    assert(ntasi_msi_initial(&p, 1, r, 3) == 0);
    assert(ntasi_aic2_t6020_build_initial_line_partition(1, old, 3) == 0);
    for (unsigned i = 0; i < 3; ++i) assert(ntasi_msi_range_equal(r+i, old+i));
    assert(ntasi_msi_graft(&p, r, 3, 1024, 0) == 0);
    assert(ntasi_aic2_t6020_graft_line_partition(old, 3, 1024, 0) == 0);
    for (unsigned i = 0; i < 3; ++i) assert(ntasi_msi_range_equal(r+i, old+i));
    puts("MSI profiles: T6050 coverage/message ownership and T6020 compatibility PASS");
    return 0;
}
