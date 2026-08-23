/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Aurora hybrid-discrete dList policy.
 *
 * Windows loads this small DLL before the full D3D UMD when it selects a GPU
 * on a hybrid system.  This machine has one hardware render adapter (AGX) and
 * a separate KMDOD scanout owner, so every Direct3D process should prefer the
 * hardware adapter over WARP.  Keep this path allocation-free and bounded.
 */

#include <windows.h>
#include <d3d9types.h>
#include <d3dumddi.h>

__declspec(dllexport) HRESULT APIENTRY
QueryDListForApplication1(BOOL *UseHighPerformanceGpu,
                          HANDLE Adapter,
                          PFND3DDDI_ESCAPECB EscapeCallback)
{
    (void)Adapter;
    (void)EscapeCallback;

    if (UseHighPerformanceGpu == NULL) {
        return E_INVALIDARG;
    }

    *UseHighPerformanceGpu = TRUE;
    return S_OK;
}

__declspec(dllexport) HRESULT APIENTRY
QueryDListForApplication2(D3DDDI_DLIST_QUERY_RESULT *Result,
                          D3DDDI_DLIST_QUERY_DECISION_FACTOR *DecisionFactor,
                          HANDLE Adapter,
                          PFND3DDDI_ESCAPECB EscapeCallback)
{
    (void)Adapter;
    (void)EscapeCallback;

    if (Result == NULL || DecisionFactor == NULL) {
        return E_INVALIDARG;
    }

    *Result = D3DDDI_DLIST_QUERY_RESULT_HIGH_PERFORMANCE_PREFERENCE;
    *DecisionFactor = D3DDDI_DLIST_QUERY_DECISION_FACTOR_DLIST_APP_ENTRY;
    return S_OK;
}
