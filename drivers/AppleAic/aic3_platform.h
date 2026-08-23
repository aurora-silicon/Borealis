/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC3_PLATFORM_H
#define NTASI_AIC3_PLATFORM_H

#include "aic3_csrt.h"

/*
 * Host-side fixture for the currently captured J714s/T6050 AIC3 layout.
 * Firmware must ultimately populate the same ABI from the live ADT rather than
 * trusting this fixture on an unknown board or SoC revision.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t6050_fixture(void);

#endif
