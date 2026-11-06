/* SPDX-License-Identifier: MIT */
#ifndef CEN_PCIE_CORE_H
#define CEN_PCIE_CORE_H
#include <stdint.h>
#include <stddef.h>
enum cen_pcie_space { CEN_ECAM, CEN_PORT, CEN_PHY, CEN_PAD };
struct cen_pcie_io {
    void *context;
    int (*read)(void *, enum cen_pcie_space, unsigned, uint32_t, unsigned, uint32_t *);
    int (*write)(void *, enum cen_pcie_space, unsigned, uint32_t, unsigned, uint32_t);
    void (*delay_us)(void *, unsigned);
};
struct cen_pcie {
    struct cen_pcie_io io;
    uint32_t bridge[6], bars[3][2], pad;
    uint16_t pcie[3], msi[3], pm[3];
    uint32_t bar_size[3];
    unsigned lanes, ready, failed, clamped, link_up;
};
/* Function 3 means the root bridge. Caller exclusively owns the controller. */
int cen_pcie_init(struct cen_pcie *, const struct cen_pcie_io *);
int cen_pcie_cycle(struct cen_pcie *);
int cen_pcie_prepare(struct cen_pcie *, unsigned function, uint64_t msi_address);
int cen_pcie_quiet(struct cen_pcie *, int function);
#endif
