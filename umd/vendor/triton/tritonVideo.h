/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "triton.h"

HRESULT APIENTRY tritonRetrieveSubObject(
    D3D10DDI_HDEVICE hDevice,
    UINT32 subDeviceId,
    SIZE_T paramSize,
    void *params,
    SIZE_T outputParamSize,
    void *outputParams);
