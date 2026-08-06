/* SPDX-License-Identifier: MIT
 *
 * GENERATED FILE -- DO NOT EDIT.
 *
 * Regenerate with:
 *     umd/tools/gen-devicefuncs.py --header <wdk>/um/d3d10umddi.h \
 *         --output umd/ddi/aurora_devicefuncs_gen.inc
 *
 * Source header: Windows Driver Kit 26100.6584 um/d3d10umddi.h
 * Tables:        D3D10DDI_DEVICEFUNCS 101, D3D11DDI_DEVICEFUNCS 150
 * Header minor:  D3D11DDI_MINOR_HEADER_VERSION 3
 *
 * Every entry is a cast of a typed trap to the header's own pfn typedef, so
 * the compiler proves the *type* of this table against the pinned WDK.  Slots
 * this driver implements are overwritten afterwards by
 * AuroraUmdFillDeviceFuncs() in aurora_devicefuncs.c.
 *
 * -Wcast-function-type-mismatch is suppressed for exactly this function and
 * nowhere else.  The mismatch is the point: the traps take only the leading
 * D3D10DDI_HDEVICE, which under AAPCS64 arrives in x0 regardless of what
 * follows it, and AAPCS64 is caller-cleanup so the surplus arguments cost
 * nothing.  aurora_trap.c carries the full argument for why that is sound
 * here and why aurora_ddi.h refuses to build for any non-ARM64 target.
 */


/* clang-format off */
#define AURORA_UMD_DEVICEFUNCS10_ENTRY_COUNT 101u
#define AURORA_UMD_DEVICEFUNCS11_ENTRY_COUNT 150u

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
#endif

static void
AuroraUmdFillDeviceFuncTraps10(D3D10DDI_DEVICEFUNCS *pFuncs)
{
    pFuncs->pfnDefaultConstantBufferUpdateSubresourceUP  = (PFND3D10DDI_RESOURCEUPDATESUBRESOURCEUP)AuroraUmdTrapVoid;
    pFuncs->pfnVsSetConstantBuffers                      = (PFND3D10DDI_SETCONSTANTBUFFERS)AuroraUmdTrapVoid;
    pFuncs->pfnPsSetShaderResources                      = (PFND3D10DDI_SETSHADERRESOURCES)AuroraUmdTrapVoid;
    pFuncs->pfnPsSetShader                               = (PFND3D10DDI_SETSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnPsSetSamplers                             = (PFND3D10DDI_SETSAMPLERS)AuroraUmdTrapVoid;
    pFuncs->pfnVsSetShader                               = (PFND3D10DDI_SETSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnDrawIndexed                               = (PFND3D10DDI_DRAWINDEXED)AuroraUmdTrapVoid;
    pFuncs->pfnDraw                                      = (PFND3D10DDI_DRAW)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicIABufferMapNoOverwrite             = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicIABufferUnmap                      = (PFND3D10DDI_RESOURCEUNMAP)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicConstantBufferMapDiscard           = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicIABufferMapDiscard                 = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicConstantBufferUnmap                = (PFND3D10DDI_RESOURCEUNMAP)AuroraUmdTrapVoid;
    pFuncs->pfnPsSetConstantBuffers                      = (PFND3D10DDI_SETCONSTANTBUFFERS)AuroraUmdTrapVoid;
    pFuncs->pfnIaSetInputLayout                          = (PFND3D10DDI_SETINPUTLAYOUT)AuroraUmdTrapVoid;
    pFuncs->pfnIaSetVertexBuffers                        = (PFND3D10DDI_IA_SETVERTEXBUFFERS)AuroraUmdTrapVoid;
    pFuncs->pfnIaSetIndexBuffer                          = (PFND3D10DDI_IA_SETINDEXBUFFER)AuroraUmdTrapVoid;
    pFuncs->pfnDrawIndexedInstanced                      = (PFND3D10DDI_DRAWINDEXEDINSTANCED)AuroraUmdTrapVoid;
    pFuncs->pfnDrawInstanced                             = (PFND3D10DDI_DRAWINSTANCED)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicResourceMapDiscard                 = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicResourceUnmap                      = (PFND3D10DDI_RESOURCEUNMAP)AuroraUmdTrapVoid;
    pFuncs->pfnGsSetConstantBuffers                      = (PFND3D10DDI_SETCONSTANTBUFFERS)AuroraUmdTrapVoid;
    pFuncs->pfnGsSetShader                               = (PFND3D10DDI_SETSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnIaSetTopology                             = (PFND3D10DDI_IA_SETTOPOLOGY)AuroraUmdTrapVoid;
    pFuncs->pfnStagingResourceMap                        = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnStagingResourceUnmap                      = (PFND3D10DDI_RESOURCEUNMAP)AuroraUmdTrapVoid;
    pFuncs->pfnVsSetShaderResources                      = (PFND3D10DDI_SETSHADERRESOURCES)AuroraUmdTrapVoid;
    pFuncs->pfnVsSetSamplers                             = (PFND3D10DDI_SETSAMPLERS)AuroraUmdTrapVoid;
    pFuncs->pfnGsSetShaderResources                      = (PFND3D10DDI_SETSHADERRESOURCES)AuroraUmdTrapVoid;
    pFuncs->pfnGsSetSamplers                             = (PFND3D10DDI_SETSAMPLERS)AuroraUmdTrapVoid;
    pFuncs->pfnSetRenderTargets                          = (PFND3D10DDI_SETRENDERTARGETS)AuroraUmdTrapVoid;
    pFuncs->pfnShaderResourceViewReadAfterWriteHazard    = (PFND3D10DDI_SHADERRESOURCEVIEWREADAFTERWRITEHAZARD)AuroraUmdTrapVoid;
    pFuncs->pfnResourceReadAfterWriteHazard              = (PFND3D10DDI_RESOURCEREADAFTERWRITEHAZARD)AuroraUmdTrapVoid;
    pFuncs->pfnSetBlendState                             = (PFND3D10DDI_SETBLENDSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnSetDepthStencilState                      = (PFND3D10DDI_SETDEPTHSTENCILSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnSetRasterizerState                        = (PFND3D10DDI_SETRASTERIZERSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnQueryEnd                                  = (PFND3D10DDI_QUERYEND)AuroraUmdTrapVoid;
    pFuncs->pfnQueryBegin                                = (PFND3D10DDI_QUERYBEGIN)AuroraUmdTrapVoid;
    pFuncs->pfnResourceCopyRegion                        = (PFND3D10DDI_RESOURCECOPYREGION)AuroraUmdTrapVoid;
    pFuncs->pfnResourceUpdateSubresourceUP               = (PFND3D10DDI_RESOURCEUPDATESUBRESOURCEUP)AuroraUmdTrapVoid;
    pFuncs->pfnSoSetTargets                              = (PFND3D10DDI_SO_SETTARGETS)AuroraUmdTrapVoid;
    pFuncs->pfnDrawAuto                                  = (PFND3D10DDI_DRAWAUTO)AuroraUmdTrapVoid;
    pFuncs->pfnSetViewports                              = (PFND3D10DDI_SETVIEWPORTS)AuroraUmdTrapVoid;
    pFuncs->pfnSetScissorRects                           = (PFND3D10DDI_SETSCISSORRECTS)AuroraUmdTrapVoid;
    pFuncs->pfnClearRenderTargetView                     = (PFND3D10DDI_CLEARRENDERTARGETVIEW)AuroraUmdTrapVoid;
    pFuncs->pfnClearDepthStencilView                     = (PFND3D10DDI_CLEARDEPTHSTENCILVIEW)AuroraUmdTrapVoid;
    pFuncs->pfnSetPredication                            = (PFND3D10DDI_SETPREDICATION)AuroraUmdTrapVoid;
    pFuncs->pfnQueryGetData                              = (PFND3D10DDI_QUERYGETDATA)AuroraUmdTrapVoid;
    pFuncs->pfnFlush                                     = (PFND3D10DDI_FLUSH)AuroraUmdTrapVoid;
    pFuncs->pfnGenMips                                   = (PFND3D10DDI_GENMIPS)AuroraUmdTrapVoid;
    pFuncs->pfnResourceCopy                              = (PFND3D10DDI_RESOURCECOPY)AuroraUmdTrapVoid;
    pFuncs->pfnResourceResolveSubresource                = (PFND3D10DDI_RESOURCERESOLVESUBRESOURCE)AuroraUmdTrapVoid;
    pFuncs->pfnResourceMap                               = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnResourceUnmap                             = (PFND3D10DDI_RESOURCEUNMAP)AuroraUmdTrapVoid;
    pFuncs->pfnResourceIsStagingBusy                     = (PFND3D10DDI_RESOURCEISSTAGINGBUSY)AuroraUmdTrapBool;
    pFuncs->pfnRelocateDeviceFuncs                       = (PFND3D10DDI_RELOCATEDEVICEFUNCS)AuroraUmdTrapVoid;
    pFuncs->pfnCalcPrivateResourceSize                   = (PFND3D10DDI_CALCPRIVATERESOURCESIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCalcPrivateOpenedResourceSize             = (PFND3D10DDI_CALCPRIVATEOPENEDRESOURCESIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateResource                            = (PFND3D10DDI_CREATERESOURCE)AuroraUmdTrapVoid;
    pFuncs->pfnOpenResource                              = (PFND3D10DDI_OPENRESOURCE)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyResource                           = (PFND3D10DDI_DESTROYRESOURCE)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateShaderResourceViewSize         = (PFND3D10DDI_CALCPRIVATESHADERRESOURCEVIEWSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateShaderResourceView                  = (PFND3D10DDI_CREATESHADERRESOURCEVIEW)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyShaderResourceView                 = (PFND3D10DDI_DESTROYSHADERRESOURCEVIEW)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateRenderTargetViewSize           = (PFND3D10DDI_CALCPRIVATERENDERTARGETVIEWSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateRenderTargetView                    = (PFND3D10DDI_CREATERENDERTARGETVIEW)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyRenderTargetView                   = (PFND3D10DDI_DESTROYRENDERTARGETVIEW)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateDepthStencilViewSize           = (PFND3D10DDI_CALCPRIVATEDEPTHSTENCILVIEWSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateDepthStencilView                    = (PFND3D10DDI_CREATEDEPTHSTENCILVIEW)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyDepthStencilView                   = (PFND3D10DDI_DESTROYDEPTHSTENCILVIEW)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateElementLayoutSize              = (PFND3D10DDI_CALCPRIVATEELEMENTLAYOUTSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateElementLayout                       = (PFND3D10DDI_CREATEELEMENTLAYOUT)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyElementLayout                      = (PFND3D10DDI_DESTROYELEMENTLAYOUT)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateBlendStateSize                 = (PFND3D10DDI_CALCPRIVATEBLENDSTATESIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateBlendState                          = (PFND3D10DDI_CREATEBLENDSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyBlendState                         = (PFND3D10DDI_DESTROYBLENDSTATE)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateDepthStencilStateSize          = (PFND3D10DDI_CALCPRIVATEDEPTHSTENCILSTATESIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateDepthStencilState                   = (PFND3D10DDI_CREATEDEPTHSTENCILSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyDepthStencilState                  = (PFND3D10DDI_DESTROYDEPTHSTENCILSTATE)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateRasterizerStateSize            = (PFND3D10DDI_CALCPRIVATERASTERIZERSTATESIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateRasterizerState                     = (PFND3D10DDI_CREATERASTERIZERSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyRasterizerState                    = (PFND3D10DDI_DESTROYRASTERIZERSTATE)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateShaderSize                     = (PFND3D10DDI_CALCPRIVATESHADERSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateVertexShader                        = (PFND3D10DDI_CREATEVERTEXSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnCreateGeometryShader                      = (PFND3D10DDI_CREATEGEOMETRYSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnCreatePixelShader                         = (PFND3D10DDI_CREATEPIXELSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnCalcPrivateGeometryShaderWithStreamOutput = (PFND3D10DDI_CALCPRIVATEGEOMETRYSHADERWITHSTREAMOUTPUT)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateGeometryShaderWithStreamOutput      = (PFND3D10DDI_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyShader                             = (PFND3D10DDI_DESTROYSHADER)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateSamplerSize                    = (PFND3D10DDI_CALCPRIVATESAMPLERSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateSampler                             = (PFND3D10DDI_CREATESAMPLER)AuroraUmdTrapVoid;
    pFuncs->pfnDestroySampler                            = (PFND3D10DDI_DESTROYSAMPLER)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateQuerySize                      = (PFND3D10DDI_CALCPRIVATEQUERYSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateQuery                               = (PFND3D10DDI_CREATEQUERY)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyQuery                              = (PFND3D10DDI_DESTROYQUERY)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCheckFormatSupport                        = (PFND3D10DDI_CHECKFORMATSUPPORT)AuroraUmdTrapVoid;
    pFuncs->pfnCheckMultisampleQualityLevels             = (PFND3D10DDI_CHECKMULTISAMPLEQUALITYLEVELS)AuroraUmdTrapVoid;
    pFuncs->pfnCheckCounterInfo                          = (PFND3D10DDI_CHECKCOUNTERINFO)AuroraUmdTrapVoid;
    pFuncs->pfnCheckCounter                              = (PFND3D10DDI_CHECKCOUNTER)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyDevice                             = (PFND3D10DDI_DESTROYDEVICE)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnSetTextFilterSize                         = (PFND3D10DDI_SETTEXTFILTERSIZE)AuroraUmdTrapVoid;
}

/* Pairs derived from D3D10DDI_DEVICEFUNCS: 10 create/destroy pairs.  Entries
 * with no exact partner are excluded deliberately:
 *   pfnDestroyShader   -- serves several pfnCreate*Shader
 *                         entries, so the rule needs the
 *                         shader path's own bookkeeping;
 *   pfnDestroyDevice   -- its constructor is on the ADAPTER
 *                         table, not this one. */
static bool
AuroraUmdCheckDestroyPairing10(const D3D10DDI_DEVICEFUNCS *pFuncs)
{
    bool ok = true;

    if ((const void *)pFuncs->pfnCreateBlendState != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateBlendState != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyBlendState == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateBlendState implemented, pfnDestroyBlendState still a stub */
    if ((const void *)pFuncs->pfnCreateDepthStencilState != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateDepthStencilState != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyDepthStencilState == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateDepthStencilState implemented, pfnDestroyDepthStencilState still a stub */
    if ((const void *)pFuncs->pfnCreateDepthStencilView != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateDepthStencilView != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyDepthStencilView == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateDepthStencilView implemented, pfnDestroyDepthStencilView still a stub */
    if ((const void *)pFuncs->pfnCreateElementLayout != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateElementLayout != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyElementLayout == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateElementLayout implemented, pfnDestroyElementLayout still a stub */
    if ((const void *)pFuncs->pfnCreateQuery != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateQuery != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyQuery == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateQuery implemented, pfnDestroyQuery still a stub */
    if ((const void *)pFuncs->pfnCreateRasterizerState != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateRasterizerState != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyRasterizerState == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateRasterizerState implemented, pfnDestroyRasterizerState still a stub */
    if ((const void *)pFuncs->pfnCreateRenderTargetView != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateRenderTargetView != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyRenderTargetView == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateRenderTargetView implemented, pfnDestroyRenderTargetView still a stub */
    if ((const void *)pFuncs->pfnCreateResource != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateResource != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyResource == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateResource implemented, pfnDestroyResource still a stub */
    if ((const void *)pFuncs->pfnCreateSampler != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateSampler != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroySampler == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateSampler implemented, pfnDestroySampler still a stub */
    if ((const void *)pFuncs->pfnCreateShaderResourceView != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateShaderResourceView != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyShaderResourceView == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateShaderResourceView implemented, pfnDestroyShaderResourceView still a stub */

    return ok;
}

static void
AuroraUmdFillDeviceFuncTraps11(D3D11DDI_DEVICEFUNCS *pFuncs)
{
    pFuncs->pfnDefaultConstantBufferUpdateSubresourceUP  = (PFND3D10DDI_RESOURCEUPDATESUBRESOURCEUP)AuroraUmdTrapVoid;
    pFuncs->pfnVsSetConstantBuffers                      = (PFND3D10DDI_SETCONSTANTBUFFERS)AuroraUmdTrapVoid;
    pFuncs->pfnPsSetShaderResources                      = (PFND3D10DDI_SETSHADERRESOURCES)AuroraUmdTrapVoid;
    pFuncs->pfnPsSetShader                               = (PFND3D10DDI_SETSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnPsSetSamplers                             = (PFND3D10DDI_SETSAMPLERS)AuroraUmdTrapVoid;
    pFuncs->pfnVsSetShader                               = (PFND3D10DDI_SETSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnDrawIndexed                               = (PFND3D10DDI_DRAWINDEXED)AuroraUmdTrapVoid;
    pFuncs->pfnDraw                                      = (PFND3D10DDI_DRAW)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicIABufferMapNoOverwrite             = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicIABufferUnmap                      = (PFND3D10DDI_RESOURCEUNMAP)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicConstantBufferMapDiscard           = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicIABufferMapDiscard                 = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicConstantBufferUnmap                = (PFND3D10DDI_RESOURCEUNMAP)AuroraUmdTrapVoid;
    pFuncs->pfnPsSetConstantBuffers                      = (PFND3D10DDI_SETCONSTANTBUFFERS)AuroraUmdTrapVoid;
    pFuncs->pfnIaSetInputLayout                          = (PFND3D10DDI_SETINPUTLAYOUT)AuroraUmdTrapVoid;
    pFuncs->pfnIaSetVertexBuffers                        = (PFND3D10DDI_IA_SETVERTEXBUFFERS)AuroraUmdTrapVoid;
    pFuncs->pfnIaSetIndexBuffer                          = (PFND3D10DDI_IA_SETINDEXBUFFER)AuroraUmdTrapVoid;
    pFuncs->pfnDrawIndexedInstanced                      = (PFND3D10DDI_DRAWINDEXEDINSTANCED)AuroraUmdTrapVoid;
    pFuncs->pfnDrawInstanced                             = (PFND3D10DDI_DRAWINSTANCED)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicResourceMapDiscard                 = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnDynamicResourceUnmap                      = (PFND3D10DDI_RESOURCEUNMAP)AuroraUmdTrapVoid;
    pFuncs->pfnGsSetConstantBuffers                      = (PFND3D10DDI_SETCONSTANTBUFFERS)AuroraUmdTrapVoid;
    pFuncs->pfnGsSetShader                               = (PFND3D10DDI_SETSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnIaSetTopology                             = (PFND3D10DDI_IA_SETTOPOLOGY)AuroraUmdTrapVoid;
    pFuncs->pfnStagingResourceMap                        = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnStagingResourceUnmap                      = (PFND3D10DDI_RESOURCEUNMAP)AuroraUmdTrapVoid;
    pFuncs->pfnVsSetShaderResources                      = (PFND3D10DDI_SETSHADERRESOURCES)AuroraUmdTrapVoid;
    pFuncs->pfnVsSetSamplers                             = (PFND3D10DDI_SETSAMPLERS)AuroraUmdTrapVoid;
    pFuncs->pfnGsSetShaderResources                      = (PFND3D10DDI_SETSHADERRESOURCES)AuroraUmdTrapVoid;
    pFuncs->pfnGsSetSamplers                             = (PFND3D10DDI_SETSAMPLERS)AuroraUmdTrapVoid;
    pFuncs->pfnSetRenderTargets                          = (PFND3D11DDI_SETRENDERTARGETS)AuroraUmdTrapVoid;
    pFuncs->pfnShaderResourceViewReadAfterWriteHazard    = (PFND3D10DDI_SHADERRESOURCEVIEWREADAFTERWRITEHAZARD)AuroraUmdTrapVoid;
    pFuncs->pfnResourceReadAfterWriteHazard              = (PFND3D10DDI_RESOURCEREADAFTERWRITEHAZARD)AuroraUmdTrapVoid;
    pFuncs->pfnSetBlendState                             = (PFND3D10DDI_SETBLENDSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnSetDepthStencilState                      = (PFND3D10DDI_SETDEPTHSTENCILSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnSetRasterizerState                        = (PFND3D10DDI_SETRASTERIZERSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnQueryEnd                                  = (PFND3D10DDI_QUERYEND)AuroraUmdTrapVoid;
    pFuncs->pfnQueryBegin                                = (PFND3D10DDI_QUERYBEGIN)AuroraUmdTrapVoid;
    pFuncs->pfnResourceCopyRegion                        = (PFND3D10DDI_RESOURCECOPYREGION)AuroraUmdTrapVoid;
    pFuncs->pfnResourceUpdateSubresourceUP               = (PFND3D10DDI_RESOURCEUPDATESUBRESOURCEUP)AuroraUmdTrapVoid;
    pFuncs->pfnSoSetTargets                              = (PFND3D10DDI_SO_SETTARGETS)AuroraUmdTrapVoid;
    pFuncs->pfnDrawAuto                                  = (PFND3D10DDI_DRAWAUTO)AuroraUmdTrapVoid;
    pFuncs->pfnSetViewports                              = (PFND3D10DDI_SETVIEWPORTS)AuroraUmdTrapVoid;
    pFuncs->pfnSetScissorRects                           = (PFND3D10DDI_SETSCISSORRECTS)AuroraUmdTrapVoid;
    pFuncs->pfnClearRenderTargetView                     = (PFND3D10DDI_CLEARRENDERTARGETVIEW)AuroraUmdTrapVoid;
    pFuncs->pfnClearDepthStencilView                     = (PFND3D10DDI_CLEARDEPTHSTENCILVIEW)AuroraUmdTrapVoid;
    pFuncs->pfnSetPredication                            = (PFND3D10DDI_SETPREDICATION)AuroraUmdTrapVoid;
    pFuncs->pfnQueryGetData                              = (PFND3D10DDI_QUERYGETDATA)AuroraUmdTrapVoid;
    pFuncs->pfnFlush                                     = (PFND3D10DDI_FLUSH)AuroraUmdTrapVoid;
    pFuncs->pfnGenMips                                   = (PFND3D10DDI_GENMIPS)AuroraUmdTrapVoid;
    pFuncs->pfnResourceCopy                              = (PFND3D10DDI_RESOURCECOPY)AuroraUmdTrapVoid;
    pFuncs->pfnResourceResolveSubresource                = (PFND3D10DDI_RESOURCERESOLVESUBRESOURCE)AuroraUmdTrapVoid;
    pFuncs->pfnResourceMap                               = (PFND3D10DDI_RESOURCEMAP)AuroraUmdTrapVoid;
    pFuncs->pfnResourceUnmap                             = (PFND3D10DDI_RESOURCEUNMAP)AuroraUmdTrapVoid;
    pFuncs->pfnResourceIsStagingBusy                     = (PFND3D10DDI_RESOURCEISSTAGINGBUSY)AuroraUmdTrapBool;
    pFuncs->pfnRelocateDeviceFuncs                       = (PFND3D11DDI_RELOCATEDEVICEFUNCS)AuroraUmdTrapVoid;
    pFuncs->pfnCalcPrivateResourceSize                   = (PFND3D11DDI_CALCPRIVATERESOURCESIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCalcPrivateOpenedResourceSize             = (PFND3D10DDI_CALCPRIVATEOPENEDRESOURCESIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateResource                            = (PFND3D11DDI_CREATERESOURCE)AuroraUmdTrapVoid;
    pFuncs->pfnOpenResource                              = (PFND3D10DDI_OPENRESOURCE)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyResource                           = (PFND3D10DDI_DESTROYRESOURCE)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateShaderResourceViewSize         = (PFND3D11DDI_CALCPRIVATESHADERRESOURCEVIEWSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateShaderResourceView                  = (PFND3D11DDI_CREATESHADERRESOURCEVIEW)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyShaderResourceView                 = (PFND3D10DDI_DESTROYSHADERRESOURCEVIEW)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateRenderTargetViewSize           = (PFND3D10DDI_CALCPRIVATERENDERTARGETVIEWSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateRenderTargetView                    = (PFND3D10DDI_CREATERENDERTARGETVIEW)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyRenderTargetView                   = (PFND3D10DDI_DESTROYRENDERTARGETVIEW)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateDepthStencilViewSize           = (PFND3D11DDI_CALCPRIVATEDEPTHSTENCILVIEWSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateDepthStencilView                    = (PFND3D11DDI_CREATEDEPTHSTENCILVIEW)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyDepthStencilView                   = (PFND3D10DDI_DESTROYDEPTHSTENCILVIEW)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateElementLayoutSize              = (PFND3D10DDI_CALCPRIVATEELEMENTLAYOUTSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateElementLayout                       = (PFND3D10DDI_CREATEELEMENTLAYOUT)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyElementLayout                      = (PFND3D10DDI_DESTROYELEMENTLAYOUT)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateBlendStateSize                 = (PFND3D10_1DDI_CALCPRIVATEBLENDSTATESIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateBlendState                          = (PFND3D10_1DDI_CREATEBLENDSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyBlendState                         = (PFND3D10DDI_DESTROYBLENDSTATE)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateDepthStencilStateSize          = (PFND3D10DDI_CALCPRIVATEDEPTHSTENCILSTATESIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateDepthStencilState                   = (PFND3D10DDI_CREATEDEPTHSTENCILSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyDepthStencilState                  = (PFND3D10DDI_DESTROYDEPTHSTENCILSTATE)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateRasterizerStateSize            = (PFND3D10DDI_CALCPRIVATERASTERIZERSTATESIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateRasterizerState                     = (PFND3D10DDI_CREATERASTERIZERSTATE)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyRasterizerState                    = (PFND3D10DDI_DESTROYRASTERIZERSTATE)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateShaderSize                     = (PFND3D10DDI_CALCPRIVATESHADERSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateVertexShader                        = (PFND3D10DDI_CREATEVERTEXSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnCreateGeometryShader                      = (PFND3D10DDI_CREATEGEOMETRYSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnCreatePixelShader                         = (PFND3D10DDI_CREATEPIXELSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnCalcPrivateGeometryShaderWithStreamOutput = (PFND3D11DDI_CALCPRIVATEGEOMETRYSHADERWITHSTREAMOUTPUT)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateGeometryShaderWithStreamOutput      = (PFND3D11DDI_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyShader                             = (PFND3D10DDI_DESTROYSHADER)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateSamplerSize                    = (PFND3D10DDI_CALCPRIVATESAMPLERSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateSampler                             = (PFND3D10DDI_CREATESAMPLER)AuroraUmdTrapVoid;
    pFuncs->pfnDestroySampler                            = (PFND3D10DDI_DESTROYSAMPLER)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateQuerySize                      = (PFND3D10DDI_CALCPRIVATEQUERYSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateQuery                               = (PFND3D10DDI_CREATEQUERY)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyQuery                              = (PFND3D10DDI_DESTROYQUERY)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCheckFormatSupport                        = (PFND3D10DDI_CHECKFORMATSUPPORT)AuroraUmdTrapVoid;
    pFuncs->pfnCheckMultisampleQualityLevels             = (PFND3D10DDI_CHECKMULTISAMPLEQUALITYLEVELS)AuroraUmdTrapVoid;
    pFuncs->pfnCheckCounterInfo                          = (PFND3D10DDI_CHECKCOUNTERINFO)AuroraUmdTrapVoid;
    pFuncs->pfnCheckCounter                              = (PFND3D10DDI_CHECKCOUNTER)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyDevice                             = (PFND3D10DDI_DESTROYDEVICE)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnSetTextFilterSize                         = (PFND3D10DDI_SETTEXTFILTERSIZE)AuroraUmdTrapVoid;
    pFuncs->pfnResourceConvert                           = (PFND3D10DDI_RESOURCECOPY)AuroraUmdTrapVoid;
    pFuncs->pfnResourceConvertRegion                     = (PFND3D10DDI_RESOURCECOPYREGION)AuroraUmdTrapVoid;
    pFuncs->pfnDrawIndexedInstancedIndirect              = (PFND3D11DDI_DRAWINDEXEDINSTANCEDINDIRECT)AuroraUmdTrapVoid;
    pFuncs->pfnDrawInstancedIndirect                     = (PFND3D11DDI_DRAWINSTANCEDINDIRECT)AuroraUmdTrapVoid;
    pFuncs->pfnCommandListExecute                        = (PFND3D11DDI_COMMANDLISTEXECUTE)AuroraUmdTrapVoid;
    pFuncs->pfnHsSetShaderResources                      = (PFND3D10DDI_SETSHADERRESOURCES)AuroraUmdTrapVoid;
    pFuncs->pfnHsSetShader                               = (PFND3D10DDI_SETSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnHsSetSamplers                             = (PFND3D10DDI_SETSAMPLERS)AuroraUmdTrapVoid;
    pFuncs->pfnHsSetConstantBuffers                      = (PFND3D10DDI_SETCONSTANTBUFFERS)AuroraUmdTrapVoid;
    pFuncs->pfnDsSetShaderResources                      = (PFND3D10DDI_SETSHADERRESOURCES)AuroraUmdTrapVoid;
    pFuncs->pfnDsSetShader                               = (PFND3D10DDI_SETSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnDsSetSamplers                             = (PFND3D10DDI_SETSAMPLERS)AuroraUmdTrapVoid;
    pFuncs->pfnDsSetConstantBuffers                      = (PFND3D10DDI_SETCONSTANTBUFFERS)AuroraUmdTrapVoid;
    pFuncs->pfnCreateHullShader                          = (PFND3D11DDI_CREATEHULLSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnCreateDomainShader                        = (PFND3D11DDI_CREATEDOMAINSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnCheckDeferredContextHandleSizes           = (PFND3D11DDI_CHECKDEFERREDCONTEXTHANDLESIZES)AuroraUmdTrapVoid;
    pFuncs->pfnCalcDeferredContextHandleSize             = (PFND3D11DDI_CALCDEFERREDCONTEXTHANDLESIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCalcPrivateDeferredContextSize            = (PFND3D11DDI_CALCPRIVATEDEFERREDCONTEXTSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateDeferredContext                     = (PFND3D11DDI_CREATEDEFERREDCONTEXT)AuroraUmdTrapVoid;
    pFuncs->pfnAbandonCommandList                        = (PFND3D11DDI_ABANDONCOMMANDLIST)AuroraUmdTrapVoid;
    pFuncs->pfnCalcPrivateCommandListSize                = (PFND3D11DDI_CALCPRIVATECOMMANDLISTSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateCommandList                         = (PFND3D11DDI_CREATECOMMANDLIST)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyCommandList                        = (PFND3D11DDI_DESTROYCOMMANDLIST)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnCalcPrivateTessellationShaderSize         = (PFND3D11DDI_CALCPRIVATETESSELLATIONSHADERSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnPsSetShaderWithIfaces                     = (PFND3D11DDI_SETSHADER_WITH_IFACES)AuroraUmdTrapVoid;
    pFuncs->pfnVsSetShaderWithIfaces                     = (PFND3D11DDI_SETSHADER_WITH_IFACES)AuroraUmdTrapVoid;
    pFuncs->pfnGsSetShaderWithIfaces                     = (PFND3D11DDI_SETSHADER_WITH_IFACES)AuroraUmdTrapVoid;
    pFuncs->pfnHsSetShaderWithIfaces                     = (PFND3D11DDI_SETSHADER_WITH_IFACES)AuroraUmdTrapVoid;
    pFuncs->pfnDsSetShaderWithIfaces                     = (PFND3D11DDI_SETSHADER_WITH_IFACES)AuroraUmdTrapVoid;
    pFuncs->pfnCsSetShaderWithIfaces                     = (PFND3D11DDI_SETSHADER_WITH_IFACES)AuroraUmdTrapVoid;
    pFuncs->pfnCreateComputeShader                       = (PFND3D11DDI_CREATECOMPUTESHADER)AuroraUmdTrapVoid;
    pFuncs->pfnCsSetShader                               = (PFND3D10DDI_SETSHADER)AuroraUmdTrapVoid;
    pFuncs->pfnCsSetShaderResources                      = (PFND3D10DDI_SETSHADERRESOURCES)AuroraUmdTrapVoid;
    pFuncs->pfnCsSetSamplers                             = (PFND3D10DDI_SETSAMPLERS)AuroraUmdTrapVoid;
    pFuncs->pfnCsSetConstantBuffers                      = (PFND3D10DDI_SETCONSTANTBUFFERS)AuroraUmdTrapVoid;
    pFuncs->pfnCalcPrivateUnorderedAccessViewSize        = (PFND3D11DDI_CALCPRIVATEUNORDEREDACCESSVIEWSIZE)AuroraUmdTrapSizeT;
    pFuncs->pfnCreateUnorderedAccessView                 = (PFND3D11DDI_CREATEUNORDEREDACCESSVIEW)AuroraUmdTrapVoid;
    pFuncs->pfnDestroyUnorderedAccessView                = (PFND3D11DDI_DESTROYUNORDEREDACCESSVIEW)AuroraUmdTrapDestroyVoid;
    pFuncs->pfnClearUnorderedAccessViewUint              = (PFND3D11DDI_CLEARUNORDEREDACCESSVIEWUINT)AuroraUmdTrapVoid;
    pFuncs->pfnClearUnorderedAccessViewFloat             = (PFND3D11DDI_CLEARUNORDEREDACCESSVIEWFLOAT)AuroraUmdTrapVoid;
    pFuncs->pfnCsSetUnorderedAccessViews                 = (PFND3D11DDI_SETUNORDEREDACCESSVIEWS)AuroraUmdTrapVoid;
    pFuncs->pfnDispatch                                  = (PFND3D11DDI_DISPATCH)AuroraUmdTrapVoid;
    pFuncs->pfnDispatchIndirect                          = (PFND3D11DDI_DISPATCHINDIRECT)AuroraUmdTrapVoid;
    pFuncs->pfnSetResourceMinLOD                         = (PFND3D11DDI_SETRESOURCEMINLOD)AuroraUmdTrapVoid;
    pFuncs->pfnCopyStructureCount                        = (PFND3D11DDI_COPYSTRUCTURECOUNT)AuroraUmdTrapVoid;
    pFuncs->pfnRecycleCommandList                        = (PFND3D11DDI_RECYCLECOMMANDLIST)AuroraUmdTrapVoid;
    pFuncs->pfnRecycleCreateCommandList                  = (PFND3D11DDI_RECYCLECREATECOMMANDLIST)AuroraUmdTrapHresult;
    pFuncs->pfnRecycleCreateDeferredContext              = (PFND3D11DDI_RECYCLECREATEDEFERREDCONTEXT)AuroraUmdTrapHresult;
    pFuncs->pfnRecycleDestroyCommandList                 = (PFND3D11DDI_DESTROYCOMMANDLIST)AuroraUmdTrapVoid;
}

/* Pairs derived from D3D11DDI_DEVICEFUNCS: 12 create/destroy pairs.  Entries
 * with no exact partner are excluded deliberately:
 *   pfnDestroyShader   -- serves several pfnCreate*Shader
 *                         entries, so the rule needs the
 *                         shader path's own bookkeeping;
 *   pfnDestroyDevice   -- its constructor is on the ADAPTER
 *                         table, not this one. */
static bool
AuroraUmdCheckDestroyPairing11(const D3D11DDI_DEVICEFUNCS *pFuncs)
{
    bool ok = true;

    if ((const void *)pFuncs->pfnCreateBlendState != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateBlendState != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyBlendState == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateBlendState implemented, pfnDestroyBlendState still a stub */
    if ((const void *)pFuncs->pfnCreateCommandList != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateCommandList != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyCommandList == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateCommandList implemented, pfnDestroyCommandList still a stub */
    if ((const void *)pFuncs->pfnCreateDepthStencilState != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateDepthStencilState != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyDepthStencilState == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateDepthStencilState implemented, pfnDestroyDepthStencilState still a stub */
    if ((const void *)pFuncs->pfnCreateDepthStencilView != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateDepthStencilView != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyDepthStencilView == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateDepthStencilView implemented, pfnDestroyDepthStencilView still a stub */
    if ((const void *)pFuncs->pfnCreateElementLayout != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateElementLayout != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyElementLayout == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateElementLayout implemented, pfnDestroyElementLayout still a stub */
    if ((const void *)pFuncs->pfnCreateQuery != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateQuery != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyQuery == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateQuery implemented, pfnDestroyQuery still a stub */
    if ((const void *)pFuncs->pfnCreateRasterizerState != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateRasterizerState != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyRasterizerState == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateRasterizerState implemented, pfnDestroyRasterizerState still a stub */
    if ((const void *)pFuncs->pfnCreateRenderTargetView != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateRenderTargetView != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyRenderTargetView == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateRenderTargetView implemented, pfnDestroyRenderTargetView still a stub */
    if ((const void *)pFuncs->pfnCreateResource != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateResource != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyResource == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateResource implemented, pfnDestroyResource still a stub */
    if ((const void *)pFuncs->pfnCreateSampler != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateSampler != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroySampler == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateSampler implemented, pfnDestroySampler still a stub */
    if ((const void *)pFuncs->pfnCreateShaderResourceView != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateShaderResourceView != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyShaderResourceView == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateShaderResourceView implemented, pfnDestroyShaderResourceView still a stub */
    if ((const void *)pFuncs->pfnCreateUnorderedAccessView != (const void *)AuroraUmdTrapVoid &&
        (const void *)pFuncs->pfnCreateUnorderedAccessView != (const void *)AuroraUmdTrapHresult &&
        (const void *)pFuncs->pfnDestroyUnorderedAccessView == (const void *)AuroraUmdTrapDestroyVoid)
        ok = false; /* pfnCreateUnorderedAccessView implemented, pfnDestroyUnorderedAccessView still a stub */

    return ok;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
/* clang-format on */
