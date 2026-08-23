// SPDX-License-Identifier: Apache-2.0
//
// Copyright © 2019 osy86. All rights reserved.
// Copyright (c) 2026 Aurora Silicon
//
// Imported from AsahiLinux/macvdmtool AppleHPMLib.h at
// b22ae518be4a8024fa82fd4309ce1510c2025aec. The include guard and one
// parameter typo were adjusted for AuroraDbg.

#pragma once

#include <IOKit/IOCFPlugIn.h>

#define kAppleHPMLibType                                                                           \
    CFUUIDGetConstantUUIDWithBytes(kCFAllocatorDefault, 0x12, 0xA1, 0xDC, 0xCF, 0xCF, 0x7A, 0x47,  \
                                   0x75, 0xBE, 0xE5, 0x9C, 0x43, 0x19, 0xF4, 0xCD, 0x2B)
#define kAppleHPMLibInterface                                                                      \
    CFUUIDGetConstantUUIDWithBytes(kCFAllocatorDefault, 0xC1, 0x3A, 0xCD, 0xD9, 0x20, 0x9E, 0x4B,  \
                                   0x01, 0xB7, 0xBE, 0xE0, 0x5C, 0xD8, 0x83, 0xC7, 0xB1)

typedef struct {
    IUNKNOWN_C_GUTS;
    uint16_t field_20;
    uint16_t field_22;
    IOReturn (*Read)(void *, uint64_t chip_addr, uint8_t data_addr, void *buffer,
                     uint64_t max_len, uint32_t flags, uint64_t *read_len);
    IOReturn (*Write)(void *, uint64_t chip_addr, uint8_t data_addr, const void *buffer,
                      uint64_t len, uint32_t flags);
    IOReturn (*Command)(void *, uint64_t chip_addr, uint32_t command, uint32_t flags);
    IOReturn (*field_40)(void);
    IOReturn (*field_48)(void);
    IOReturn (*field_50)(void);
} AppleHPMLib;
