/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_event_backing.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-event-backing: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int main(void)
{
    struct ntasi_agx_event_backing_config config = {
        UINT64_C(0xffffffa800100000), UINT64_C(0xffffffa000100000)};
    struct ntasi_agx_event_backing_buffers buffers;
    struct ntasi_agx_event_slot_addresses address;
    uint8_t driver[NTASI_AGX_EVENT_ARRAY_SIZE];
    uint8_t firmware[NTASI_AGX_EVENT_ARRAY_SIZE];
    uint8_t snapshot[NTASI_AGX_EVENT_ARRAY_SIZE];

    memset(driver, 0xa5, sizeof(driver));
    memset(firmware, 0x5a, sizeof(firmware));
    buffers.driver_stamps.data = driver;
    buffers.driver_stamps.size = sizeof(driver);
    buffers.firmware_stamps.data = firmware;
    buffers.firmware_stamps.size = sizeof(firmware);
    check(ntasi_agx_event_backing_init(&config, &buffers) ==
              NTASI_AGX_EVENT_BACKING_OK,
          "initialize exact driver/firmware stamp arrays");
    for (uint32_t slot = 0; slot < NTASI_AGX_EVENT_SLOT_COUNT; slot++)
        check(get_u32le(driver + slot * NTASI_AGX_EVENT_STAMP_SIZE) ==
                  slot << 24,
              "driver stamp starts at source slot generation");
    for (size_t i = 0; i < sizeof(firmware); i++)
        check(firmware[i] == 0, "firmware stamp array starts zeroed");
    check(ntasi_agx_event_slot_query(&config, 127, &address) ==
              NTASI_AGX_EVENT_BACKING_OK &&
              address.driver_stamp_dva == config.driver_stamps_dva + 0x1fcu &&
              address.firmware_stamp_dva ==
                  config.firmware_stamps_dva + 0x1fcu,
          "query final event slot addresses");

    memcpy(snapshot, driver, sizeof(snapshot));
    config.firmware_stamps_dva = config.driver_stamps_dva;
    check(ntasi_agx_event_backing_init(&config, &buffers) ==
              NTASI_AGX_EVENT_BACKING_ERR_OVERLAP &&
              memcmp(snapshot, driver, sizeof(snapshot)) == 0,
          "overlap failure leaves output untouched");
    check(ntasi_agx_event_slot_query(&config, 128, &address) ==
              NTASI_AGX_EVENT_BACKING_ERR_ARGUMENT,
          "reject event slot outside firmware table");
    printf("agx-event-backing: exact 128-slot stamp arrays passed\n");
    return 0;
}
