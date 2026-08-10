/*
 * Copyright 2026 Turing Software LLC
 * Copyright 2026 Aurora Silicon contributors
 * SPDX-License-Identifier: MIT
 *
 * Aurora DXGI seam for the vendored Triton DDI bridge.  Derived from the
 * wiring in Triton's MIT tritonDxgi.c at the commit recorded in
 * vendor/triton/PROVENANCE.txt; virtio scanout and dmabuf assumptions are not
 * carried over.
 *
 * Presentation is armed only when a TRITON_RESOURCE has a D3DKMT allocation.
 * The preferred path aliases that allocation directly into Honeykrisp. If
 * dxgkrnl scopes it to the outer D3D runtime device, a bounded staging readback
 * copies the completed GPU pixels into its CPU-visible allocation before the
 * same pfnPresentCb submission, so the fallback never presents stale storage.
 */

#include <stdint.h>

#include "triton.h"
#include "tritonDxgi.h"
#include "tritonPresent.h"
#include "triton_log.h"

static HRESULT
tritonCopyPresentToRuntimeAllocation(PTRITON_DEVICE pD,
                                     PTRITON_RESOURCE src)
{
    D3D11_MAPPED_SUBRESOURCE mapped;
    D3DDDICB_LOCK2 lock;
    D3DDDICB_UNLOCK2 unlock;
    SIZE_T row_bytes;
    SIZE_T copy_bytes;
    HRESULT hr;
    BOOL mapped_ok = FALSE;
    BOOL locked = FALSE;

    if (pD == NULL || src == NULL)
        return E_INVALIDARG;
    if (!src->UsesCpuPresentCopy)
        return S_OK;
    if (pD->pCtx1 == NULL || src->pResource == NULL ||
        src->pPresentStaging == NULL || src->hKMAllocation == 0u ||
        pD->KTCallbacks.pfnLock2Cb == NULL ||
        pD->KTCallbacks.pfnUnlock2Cb == NULL ||
        src->Width == 0u || src->Height == 0u ||
        src->Width > (UINT_MAX / 4u))
        return DXGI_ERROR_UNSUPPORTED;
    switch (src->Format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        break;
    default:
        return DXGI_ERROR_UNSUPPORTED;
    }
    row_bytes = (SIZE_T)src->Width * 4u;
    if ((SIZE_T)src->Height > SIZE_MAX / row_bytes)
        return E_INVALIDARG;
    copy_bytes = row_bytes * (SIZE_T)src->Height;
    if (copy_bytes > src->PresentAllocationSize)
        return E_INVALIDARG;

    memset(&mapped, 0, sizeof(mapped));
    memset(&lock, 0, sizeof(lock));
    memset(&unlock, 0, sizeof(unlock));
    if (pD->presentLockInit)
        EnterCriticalSection(&pD->presentLock);
    TR_LOG("present: CPU shadow copy begin allocation=%u", 
           (unsigned)src->hKMAllocation);
    ID3D11DeviceContext1_CopyResource(
        pD->pCtx1, (ID3D11Resource *)src->pPresentStaging, src->pResource);
    TR_LOG("present: CPU shadow map begin allocation=%u",
           (unsigned)src->hKMAllocation);
    hr = ID3D11DeviceContext1_Map(
        pD->pCtx1, (ID3D11Resource *)src->pPresentStaging, 0u,
        D3D11_MAP_READ, 0u, &mapped);
    TR_LOG("present: CPU shadow map end allocation=%u hr=0x%08lx",
           (unsigned)src->hKMAllocation, (unsigned long)hr);
    if (FAILED(hr))
        goto done;
    mapped_ok = TRUE;
    if (mapped.pData == NULL || mapped.RowPitch < row_bytes) {
        hr = E_FAIL;
        goto done;
    }

    lock.hAllocation = src->hKMAllocation;
    TR_LOG("present: Lock2 begin allocation=%u",
           (unsigned)src->hKMAllocation);
    hr = pD->KTCallbacks.pfnLock2Cb(pD->hRTDevice.handle, &lock);
    TR_LOG("present: Lock2 end allocation=%u hr=0x%08lx pData=%p",
           (unsigned)src->hKMAllocation, (unsigned long)hr, lock.pData);
    if (FAILED(hr))
        goto done;
    locked = TRUE;
    if (lock.pData == NULL) {
        hr = E_FAIL;
        goto done;
    }
    for (UINT y = 0u; y < src->Height; ++y) {
        memcpy((uint8_t *)lock.pData + (SIZE_T)y * row_bytes,
               (const uint8_t *)mapped.pData +
                   (SIZE_T)y * (SIZE_T)mapped.RowPitch,
               row_bytes);
    }
    hr = S_OK;
    TR_LOG("present: CPU shadow copy end allocation=%u bytes=%llu",
           (unsigned)src->hKMAllocation,
           (unsigned long long)copy_bytes);

done:
    if (locked) {
        HRESULT unlock_hr;
        unlock.hAllocation = src->hKMAllocation;
        unlock_hr = pD->KTCallbacks.pfnUnlock2Cb(
            pD->hRTDevice.handle, &unlock);
        if (SUCCEEDED(hr) && FAILED(unlock_hr))
            hr = unlock_hr;
    }
    if (mapped_ok)
        ID3D11DeviceContext1_Unmap(
            pD->pCtx1, (ID3D11Resource *)src->pPresentStaging, 0u);
    if (pD->presentLockInit)
        LeaveCriticalSection(&pD->presentLock);
    if (FAILED(hr))
        TR_LOG("Present CPU copy failed allocation=%u hr=0x%08lx",
               (unsigned)src->hKMAllocation, (unsigned long)hr);
    return hr;
}

static HRESULT
tritonSubmitPresent(PTRITON_DEVICE pD, PTRITON_RESOURCE src,
                    PTRITON_RESOURCE dst, void *context)
{
    DXGIDDICB_PRESENT cb;
    HRESULT hr;

    if (pD == NULL || src == NULL)
        return E_INVALIDARG;
    InterlockedIncrement(&pD->presentInFlight);
    if (pD->hKMContext == NULL)
        tritonPresentEnsureKernelContext(pD);
    if (pD->hKMContext == NULL || pD->pfnPresentCb == NULL ||
        src->hKMAllocation == 0) {
        InterlockedDecrement(&pD->presentInFlight);
        TR_LOG("Present refused: no aliasing D3DKMT allocation");
        return DXGI_ERROR_UNSUPPORTED;
    }

    hr = tritonCopyPresentToRuntimeAllocation(pD, src);
    if (FAILED(hr)) {
        InterlockedDecrement(&pD->presentInFlight);
        return hr;
    }
    ID3D11DeviceContext1_Flush(pD->pCtx1);
    memset(&cb, 0, sizeof(cb));
    cb.hSrcAllocation = src->hKMAllocation;
    cb.hDstAllocation = dst ? dst->hKMAllocation : 0;
    cb.pDXGIContext = context;
    cb.hContext = pD->hKMContext;
    if (pD->presentLockInit)
        EnterCriticalSection(&pD->kmCtxLock);
    TR_LOG("present: PresentCb begin allocation=%u context=%p",
           (unsigned)src->hKMAllocation, pD->hKMContext);
    hr = pD->pfnPresentCb(pD->hRTDevice.handle, &cb);
    TR_LOG("present: PresentCb end allocation=%u hr=0x%08lx",
           (unsigned)src->hKMAllocation, (unsigned long)hr);
    if (pD->presentLockInit)
        LeaveCriticalSection(&pD->kmCtxLock);
    InterlockedDecrement(&pD->presentInFlight);
    return hr;
}

static HRESULT APIENTRY
tritonDxgiPresent(DXGI_DDI_ARG_PRESENT *args)
{
    if (args == NULL)
        return E_INVALIDARG;
    return tritonSubmitPresent(
        (PTRITON_DEVICE)(uintptr_t)args->hDevice,
        (PTRITON_RESOURCE)(uintptr_t)args->hSurfaceToPresent,
        (PTRITON_RESOURCE)(uintptr_t)args->hDstResource,
        args->pDXGIContext);
}

static HRESULT APIENTRY
tritonDxgiGetGammaCaps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *args)
{
    DXGI_GAMMA_CONTROL_CAPABILITIES *caps;
    if (args == NULL || args->pGammaCapabilities == NULL)
        return E_INVALIDARG;
    caps = args->pGammaCapabilities;
    memset(caps, 0, sizeof(*caps));
    caps->MinConvertedValue = 0.0f;
    caps->MaxConvertedValue = 1.0f;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiSetDisplayMode(DXGI_DDI_ARG_SETDISPLAYMODE *args)
{
    PTRITON_DEVICE pD;
    PTRITON_RESOURCE r;
    D3DDDICB_SETDISPLAYMODE cb;
    if (args == NULL)
        return E_INVALIDARG;
    pD = (PTRITON_DEVICE)(uintptr_t)args->hDevice;
    r = (PTRITON_RESOURCE)(uintptr_t)args->hResource;
    if (pD == NULL || r == NULL || r->hKMAllocation == 0 ||
        pD->KTCallbacks.pfnSetDisplayModeCb == NULL)
        return DXGI_ERROR_UNSUPPORTED;
    memset(&cb, 0, sizeof(cb));
    cb.hPrimaryAllocation = r->hKMAllocation;
    return pD->KTCallbacks.pfnSetDisplayModeCb(pD->hRTDevice.handle, &cb);
}

static HRESULT APIENTRY
tritonDxgiSetResourcePriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *args)
{
    (void)args;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiQueryResourceResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *args)
{
    if (args == NULL || args->pStatus == NULL)
        return E_INVALIDARG;
    for (SIZE_T i = 0; i < args->Resources; ++i)
        args->pStatus[i] = DXGI_DDI_RESIDENCY_FULLY_RESIDENT;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiRotateResourceIdentities(
    DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *args)
{
    PTRITON_DEVICE pD;
    PTRITON_RESOURCE first;
    ID3D11Resource *resource;
    D3DKMT_HANDLE kmResource, allocation;
    D3DKMT_HANDLE importAllocation, importResource;
    ID3D11Texture2D *presentStaging;
    SIZE_T presentAllocationSize;
    BOOL shared, presentable, ownsKmResource;
    BOOL usesCpuPresentCopy;

    if (args == NULL)
        return E_INVALIDARG;
    pD = (PTRITON_DEVICE)(uintptr_t)args->hDevice;
    if (pD == NULL || args->Resources < 2 || args->pResources == NULL)
        return S_OK;
    for (UINT i = 0; i < args->Resources; ++i) {
        PTRITON_RESOURCE r = (PTRITON_RESOURCE)(uintptr_t)args->pResources[i];
        if (r == NULL || r->pResource == NULL)
            return E_INVALIDARG;
    }

    first = (PTRITON_RESOURCE)(uintptr_t)args->pResources[0];
    resource = first->pResource;
    kmResource = first->hKMResource;
    allocation = first->hKMAllocation;
    importAllocation = first->hImportAlloc;
    importResource = first->hImportResKmt;
    presentStaging = first->pPresentStaging;
    presentAllocationSize = first->PresentAllocationSize;
    shared = first->IsShared;
    presentable = first->IsPresentable;
    ownsKmResource = first->OwnsKmResource;
    usesCpuPresentCopy = first->UsesCpuPresentCopy;
    for (UINT i = 0; i + 1 < args->Resources; ++i) {
        PTRITON_RESOURCE a = (PTRITON_RESOURCE)(uintptr_t)args->pResources[i];
        PTRITON_RESOURCE b = (PTRITON_RESOURCE)(uintptr_t)args->pResources[i + 1];
        a->pResource = b->pResource;
        a->hKMResource = b->hKMResource;
        a->hKMAllocation = b->hKMAllocation;
        a->hImportAlloc = b->hImportAlloc;
        a->hImportResKmt = b->hImportResKmt;
        a->pPresentStaging = b->pPresentStaging;
        a->PresentAllocationSize = b->PresentAllocationSize;
        a->IsShared = b->IsShared;
        a->IsPresentable = b->IsPresentable;
        a->OwnsKmResource = b->OwnsKmResource;
        a->UsesCpuPresentCopy = b->UsesCpuPresentCopy;
    }
    {
        PTRITON_RESOURCE last =
            (PTRITON_RESOURCE)(uintptr_t)args->pResources[args->Resources - 1];
        last->pResource = resource;
        last->hKMResource = kmResource;
        last->hKMAllocation = allocation;
        last->hImportAlloc = importAllocation;
        last->hImportResKmt = importResource;
        last->pPresentStaging = presentStaging;
        last->PresentAllocationSize = presentAllocationSize;
        last->IsShared = shared;
        last->IsPresentable = presentable;
        last->OwnsKmResource = ownsKmResource;
        last->UsesCpuPresentCopy = usesCpuPresentCopy;
    }
    for (UINT i = 0; i < args->Resources; ++i) {
        HRESULT hr = tritonResourceRecreateViews(
            pD, (PTRITON_RESOURCE)(uintptr_t)args->pResources[i]);
        if (FAILED(hr))
            return hr;
    }
    return S_OK;
}

static HRESULT
tritonDxgiBltCommon(DXGI_DDI_HDEVICE hDevice,
                    DXGI_DDI_HRESOURCE hDst, UINT dstSubresource,
                    UINT dstLeft, UINT dstTop, UINT dstRight, UINT dstBottom,
                    DXGI_DDI_HRESOURCE hSrc, UINT srcSubresource,
                    UINT srcLeft, UINT srcTop, UINT srcRight, UINT srcBottom,
                    DXGI_DDI_ARG_BLT_FLAGS flags, DXGI_DDI_MODE_ROTATION rotate)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(uintptr_t)hDevice;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)(uintptr_t)hDst;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)(uintptr_t)hSrc;
    D3D11_BOX box;

    if (pD == NULL || dst == NULL || src == NULL ||
        dst->pResource == NULL || src->pResource == NULL)
        return E_INVALIDARG;
    if (rotate != DXGI_DDI_MODE_ROTATION_IDENTITY || flags.Convert || flags.Stretch)
        return DXGI_ERROR_UNSUPPORTED;
    if (flags.Resolve) {
        ID3D11DeviceContext1_ResolveSubresource(pD->pCtx1, dst->pResource,
            dstSubresource, src->pResource, srcSubresource, dst->Format);
    } else {
        memset(&box, 0, sizeof(box));
        box.left = srcLeft;
        box.top = srcTop;
        box.front = 0;
        box.right = srcRight;
        box.bottom = srcBottom;
        box.back = 1;
        if (box.right <= box.left || box.bottom <= box.top)
            return E_INVALIDARG;
        if (dstRight <= dstLeft || dstBottom <= dstTop)
            return E_INVALIDARG;
        if (dstRight - dstLeft != box.right - box.left ||
            dstBottom - dstTop != box.bottom - box.top)
            return DXGI_ERROR_UNSUPPORTED;
        ID3D11DeviceContext1_CopySubresourceRegion(pD->pCtx1, dst->pResource,
            dstSubresource, dstLeft, dstTop, 0, src->pResource, srcSubresource,
            &box);
    }
    if (flags.Present)
        ID3D11DeviceContext1_Flush(pD->pCtx1);
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiBlt(DXGI_DDI_ARG_BLT *args)
{
    PTRITON_RESOURCE src;
    if (args == NULL)
        return E_INVALIDARG;
    src = (PTRITON_RESOURCE)(uintptr_t)args->hSrcResource;
    if (src == NULL)
        return E_INVALIDARG;
    return tritonDxgiBltCommon(args->hDevice, args->hDstResource,
        args->DstSubresource, args->DstLeft, args->DstTop, args->DstRight,
        args->DstBottom, args->hSrcResource, args->SrcSubresource,
        0, 0, src->Width, src->Height, args->Flags, args->Rotate);
}

static HRESULT APIENTRY
tritonDxgiResolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *args)
{
    (void)args;
    return DXGI_ERROR_UNSUPPORTED;
}

static HRESULT APIENTRY
tritonDxgiBlt1(DXGI_DDI_ARG_BLT1 *args)
{
    if (args == NULL)
        return E_INVALIDARG;
    return tritonDxgiBltCommon(args->hDevice, args->hDstResource,
        args->DstSubresource, args->DstLeft, args->DstTop, args->DstRight,
        args->DstBottom, args->hSrcResource, args->SrcSubresource,
        args->SrcLeft, args->SrcTop, args->SrcRight, args->SrcBottom,
        args->Flags, args->Rotate);
}

static HRESULT APIENTRY
tritonDxgiOfferResources(DXGI_DDI_ARG_OFFERRESOURCES *args)
{
    (void)args;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiReclaimResources(DXGI_DDI_ARG_RECLAIMRESOURCES *args)
{
    if (args == NULL)
        return E_INVALIDARG;
    if (args->pDiscarded != NULL)
        for (UINT i = 0; i < args->Resources; ++i)
            args->pDiscarded[i] = FALSE;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiPresent1(DXGI_DDI_ARG_PRESENT1 *args)
{
    if (args == NULL || args->SurfacesToPresent == 0 ||
        args->phSurfacesToPresent == NULL)
        return E_INVALIDARG;
    return tritonSubmitPresent(
        (PTRITON_DEVICE)(uintptr_t)args->hDevice,
        (PTRITON_RESOURCE)(uintptr_t)args->phSurfacesToPresent[0].hSurface,
        (PTRITON_RESOURCE)(uintptr_t)args->hDstResource,
        args->pDXGIContext);
}

static HRESULT APIENTRY
tritonDxgiCheckPresentDurationSupport(
    DXGI_DDI_ARG_CHECKPRESENTDURATIONSUPPORT *args)
{
    if (args == NULL)
        return E_INVALIDARG;
    args->ClosestSmallerDuration = 0;
    args->ClosestLargerDuration = 0;
    return S_OK;
}

static void
tritonFillDxgiBase(DXGI_DDI_BASE_FUNCTIONS *p)
{
    memset(p, 0, sizeof(*p));
    p->pfnPresent = tritonDxgiPresent;
    p->pfnGetGammaCaps = tritonDxgiGetGammaCaps;
    p->pfnSetDisplayMode = tritonDxgiSetDisplayMode;
    p->pfnSetResourcePriority = tritonDxgiSetResourcePriority;
    p->pfnQueryResourceResidency = tritonDxgiQueryResourceResidency;
    p->pfnRotateResourceIdentities = tritonDxgiRotateResourceIdentities;
    p->pfnBlt = tritonDxgiBlt;
}

static void
tritonFillDxgi11(DXGI1_1_DDI_BASE_FUNCTIONS *p)
{
    memset(p, 0, sizeof(*p));
    tritonFillDxgiBase((DXGI_DDI_BASE_FUNCTIONS *)p);
    p->pfnResolveSharedResource = tritonDxgiResolveSharedResource;
}

static void
tritonFillDxgi12(DXGI1_2_DDI_BASE_FUNCTIONS *p)
{
    memset(p, 0, sizeof(*p));
    tritonFillDxgi11((DXGI1_1_DDI_BASE_FUNCTIONS *)p);
    p->pfnBlt1 = tritonDxgiBlt1;
    p->pfnOfferResources = tritonDxgiOfferResources;
    p->pfnReclaimResources = tritonDxgiReclaimResources;
}

static void
tritonFillDxgi13(DXGI1_3_DDI_BASE_FUNCTIONS *p)
{
    memset(p, 0, sizeof(*p));
    p->pfnPresent = tritonDxgiPresent;
    p->pfnGetGammaCaps = tritonDxgiGetGammaCaps;
    p->pfnSetDisplayMode = tritonDxgiSetDisplayMode;
    p->pfnSetResourcePriority = tritonDxgiSetResourcePriority;
    p->pfnQueryResourceResidency = tritonDxgiQueryResourceResidency;
    p->pfnRotateResourceIdentities = tritonDxgiRotateResourceIdentities;
    p->pfnBlt = tritonDxgiBlt;
    p->pfnResolveSharedResource = tritonDxgiResolveSharedResource;
    p->pfnBlt1 = tritonDxgiBlt1;
    p->pfnOfferResources = tritonDxgiOfferResources;
    p->pfnReclaimResources = tritonDxgiReclaimResources;
    p->pfnPresent1 = tritonDxgiPresent1;
    p->pfnCheckPresentDurationSupport = tritonDxgiCheckPresentDurationSupport;
}

void
tritonInstallDXGIFuncs(PTRITON_DEVICE pD,
                       const D3D10DDIARG_CREATEDEVICE *args)
{
    if (args == NULL || args->DXGIBaseDDI.pDXGIDDIBaseFunctions == NULL)
        return;
    if (pD != NULL && args->DXGIBaseDDI.pDXGIBaseCallbacks != NULL)
        pD->pfnPresentCb = args->DXGIBaseDDI.pDXGIBaseCallbacks->pfnPresentCb;

    if (IS_DXGI1_3_BASE_FUNCTIONS(args->Interface, args->Version))
        tritonFillDxgi13(args->DXGIBaseDDI.pDXGIDDIBaseFunctions4);
    else if (IS_DXGI1_2_BASE_FUNCTIONS(args->Interface, args->Version))
        tritonFillDxgi12(args->DXGIBaseDDI.pDXGIDDIBaseFunctions3);
    else if (IS_DXGI1_1_BASE_FUNCTIONS(args->Interface, args->Version))
        tritonFillDxgi11(args->DXGIBaseDDI.pDXGIDDIBaseFunctions2);
    else
        tritonFillDxgiBase(args->DXGIBaseDDI.pDXGIDDIBaseFunctions);
}
