/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "ApplePcieCore.h"

#include <stddef.h>

/* Lowest set bit of a contiguous mask = the FIELD_PREP/FIELD_GET shift.
 * Mirrors m1n1's _FIELD_LSB()-then-multiply trick (types.h:55-57), done via
 * a real shift so it's usable as an ordinary bit-count instead of a value. */
uint32_t ntasi_pcie_field_shift(uint64_t mask)
{
    uint32_t shift = 0;

    if (mask == 0)
        return 0;
    while ((mask & 1ull) == 0) {
        mask >>= 1;
        shift++;
    }
    return shift;
}

uint64_t ntasi_pcie_field_prep(uint64_t mask, uint64_t val)
{
    return (val << ntasi_pcie_field_shift(mask)) & mask;
}

uint64_t ntasi_pcie_field_get(uint64_t mask, uint64_t val)
{
    return (val & mask) >> ntasi_pcie_field_shift(mask);
}

int ntasi_pcie_ecam_offset(uint32_t bus, uint32_t dev, uint32_t fn, uint32_t reg,
                           uint64_t *offset)
{
    if (offset == NULL)
        return NTASI_PCIE_ERR_ARGUMENT;
    if (bus >= NTASI_PCIE_ECAM_BUS_COUNT)
        return NTASI_PCIE_ERR_BUS_RANGE;
    if (dev >= NTASI_PCIE_ECAM_DEV_COUNT)
        return NTASI_PCIE_ERR_DEV_RANGE;
    if (fn >= NTASI_PCIE_ECAM_FUNC_COUNT)
        return NTASI_PCIE_ERR_FUNC_RANGE;
    if (reg >= NTASI_PCIE_ECAM_REG_SIZE)
        return NTASI_PCIE_ERR_REG_RANGE;
    if ((reg % NTASI_PCIE_ECAM_REG_ALIGN) != 0)
        return NTASI_PCIE_ERR_REG_ALIGN;

    *offset = ((uint64_t)bus << NTASI_PCIE_ECAM_BUS_SHIFT) |
              ((uint64_t)dev << NTASI_PCIE_ECAM_DEV_SHIFT) |
              ((uint64_t)fn << NTASI_PCIE_ECAM_FUNC_SHIFT) | (uint64_t)reg;
    return NTASI_PCIE_OK;
}

int ntasi_pcie_ecam_address(uint64_t ecam_base, uint32_t bus, uint32_t dev, uint32_t fn,
                            uint32_t reg, uint64_t *address)
{
    uint64_t off;
    int status;

    if (address == NULL)
        return NTASI_PCIE_ERR_ARGUMENT;

    status = ntasi_pcie_ecam_offset(bus, dev, fn, reg, &off);
    if (status != NTASI_PCIE_OK)
        return status;

    if (ecam_base > (UINT64_MAX - off))
        return NTASI_PCIE_ERR_OVERFLOW;

    *address = ecam_base + off;
    return NTASI_PCIE_OK;
}

int ntasi_pcie_port_config_offset(uint32_t port, uint64_t *offset)
{
    if (offset == NULL)
        return NTASI_PCIE_ERR_ARGUMENT;
    if (port >= NTASI_PCIE_MAX_PORTS)
        return NTASI_PCIE_ERR_PORT_RANGE;

    *offset = (uint64_t)port * NTASI_PCIE_PORT_CONFIG_STRIDE;
    return NTASI_PCIE_OK;
}

int ntasi_pcie_port_config_address(uint64_t ecam_base, uint32_t port, uint64_t *address)
{
    uint64_t off;
    int status;

    if (address == NULL)
        return NTASI_PCIE_ERR_ARGUMENT;

    status = ntasi_pcie_port_config_offset(port, &off);
    if (status != NTASI_PCIE_OK)
        return status;

    if (ecam_base > (UINT64_MAX - off))
        return NTASI_PCIE_ERR_OVERFLOW;

    *address = ecam_base + off;
    return NTASI_PCIE_OK;
}

int ntasi_pcie_phy_offset(uint32_t phy, uint64_t *offset)
{
    if (offset == NULL)
        return NTASI_PCIE_ERR_ARGUMENT;
    if (phy >= NTASI_PCIE_MAX_PHYS)
        return NTASI_PCIE_ERR_PHY_RANGE;

    *offset = (uint64_t)phy * NTASI_PCIE_PHY_STRIDE;
    return NTASI_PCIE_OK;
}

int ntasi_pcie_phy_address(uint64_t phy_base0, uint32_t phy, uint64_t *address)
{
    uint64_t off;
    int status;

    if (address == NULL)
        return NTASI_PCIE_ERR_ARGUMENT;

    status = ntasi_pcie_phy_offset(phy, &off);
    if (status != NTASI_PCIE_OK)
        return status;

    if (phy_base0 > (UINT64_MAX - off))
        return NTASI_PCIE_ERR_OVERFLOW;

    *address = phy_base0 + off;
    return NTASI_PCIE_OK;
}

int ntasi_pcie_phyip_offset(uint32_t phy, uint64_t *offset)
{
    if (offset == NULL)
        return NTASI_PCIE_ERR_ARGUMENT;
    if (phy >= NTASI_PCIE_MAX_PHYS)
        return NTASI_PCIE_ERR_PHY_RANGE;

    *offset = (uint64_t)phy * NTASI_PCIE_PHYIP_STRIDE;
    return NTASI_PCIE_OK;
}

int ntasi_pcie_phyip_address(uint64_t phyip_base0, uint32_t phy, uint64_t *address)
{
    uint64_t off;
    int status;

    if (address == NULL)
        return NTASI_PCIE_ERR_ARGUMENT;

    status = ntasi_pcie_phyip_offset(phy, &off);
    if (status != NTASI_PCIE_OK)
        return status;

    if (phyip_base0 > (UINT64_MAX - off))
        return NTASI_PCIE_ERR_OVERFLOW;

    *address = phyip_base0 + off;
    return NTASI_PCIE_OK;
}
