/*
 * Copyright 2026 Turing Software LLC
 * Copyright 2026 Aurora Silicon contributors
 * SPDX-License-Identifier: MIT
 *
 * Aurora resource seam for the vendored Triton DDI bridge.
 *
 * This file is derived from Triton's MIT tritonResource.c at the commit
 * recorded in vendor/triton/PROVENANCE.txt.  The DDI-to-D3D11 forwarding
 * remains structurally the same; the virtio blob/res_id/dmabuf sharing model
 * is deliberately absent.
 *
 * STORAGE MODEL
 * -------------
 * Resources created below are real ID3D11 resources owned by the renamed
 * DXVK backend.  DXVK reaches Honeykrisp, whose Windows winsys allocates only
 * through D3DKMT/dxgkrnl.  There is no CPU-side shadow or AGX private-device
 * allocation here.
 *
 * Shared/present resources first attempt to use one dxgkrnl allocation. The
 * outer D3D runtime creates it through pfnAllocateCb, then Aurora's private
 * renamed-DXVK interop method tries to import that same process-local
 * allocation into Honeykrisp as borrowed OPAQUE_WIN32_KMT storage. dxgkrnl
 * DOES scope the allocation to the outer D3D device (measured: 45/45 tagged
 * imports refused) while DXVK owns a separate D3DKMT device, so that route
 * only remains as a zero-cost A/B probe. Presentable resources therefore
 * have a bounded CPU-copy fallback: GPU rendering stays in Honeykrisp, and
 * Present copies the completed pixels through a staging texture into the
 * runtime allocation. OpenResource consumers instead alias the producer's
 * pixels through a real dxgkrnl share: D3DKMTShareObjects on the delivered
 * hKMResource, opened into Honeykrisp's own device (tritonOpenNtShareTexture).
 */

#include "triton.h"
#include "triton_log.h"
#include "agxw_contract.h"

#include <stdint.h>
#include <winioctl.h>

typedef uint64_t TRITON_VK_IMAGE;
typedef struct TRITON_VK_MEMORY_REQUIREMENTS {
    uint64_t size;
    uint64_t alignment;
    uint32_t memoryTypeBits;
    uint32_t padding;
} TRITON_VK_MEMORY_REQUIREMENTS;

typedef struct TRITON_VK_IMAGE_SUBRESOURCE {
    uint32_t aspectMask;
    uint32_t mipLevel;
    uint32_t arrayLayer;
} TRITON_VK_IMAGE_SUBRESOURCE;

typedef struct TRITON_VK_SUBRESOURCE_LAYOUT {
    uint64_t offset;
    uint64_t size;
    uint64_t rowPitch;
    uint64_t arrayPitch;
    uint64_t depthPitch;
} TRITON_VK_SUBRESOURCE_LAYOUT;

typedef struct TRITON_VK_INTEROP_DEVICE TRITON_VK_INTEROP_DEVICE;
typedef struct TRITON_VK_INTEROP_DEVICE1 TRITON_VK_INTEROP_DEVICE1;
typedef struct TRITON_VK_INTEROP_SURFACE TRITON_VK_INTEROP_SURFACE;

typedef struct TRITON_VK_INTEROP_DEVICE_VTBL {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(TRITON_VK_INTEROP_DEVICE *,
                                                 REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(TRITON_VK_INTEROP_DEVICE *);
    ULONG (STDMETHODCALLTYPE *Release)(TRITON_VK_INTEROP_DEVICE *);
    void (STDMETHODCALLTYPE *GetVulkanHandles)(TRITON_VK_INTEROP_DEVICE *,
                                                void **, void **, void **);
} TRITON_VK_INTEROP_DEVICE_VTBL;

struct TRITON_VK_INTEROP_DEVICE {
    const TRITON_VK_INTEROP_DEVICE_VTBL *lpVtbl;
};

/* Flat C form of DXVK's IDXGIVkInteropDevice1 vtable. The first nine methods
 * are the inherited IUnknown/IDXGIVkInteropDevice slots; the Aurora local-
 * allocation method is appended after the stock Device1 methods so every
 * pre-existing slot remains ABI-identical. */
typedef struct TRITON_VK_INTEROP_DEVICE1_VTBL {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(TRITON_VK_INTEROP_DEVICE1 *,
                                                 REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(TRITON_VK_INTEROP_DEVICE1 *);
    ULONG (STDMETHODCALLTYPE *Release)(TRITON_VK_INTEROP_DEVICE1 *);
    void (STDMETHODCALLTYPE *GetVulkanHandles)(TRITON_VK_INTEROP_DEVICE1 *,
                                                void **, void **, void **);
    void (STDMETHODCALLTYPE *GetSubmissionQueue)(TRITON_VK_INTEROP_DEVICE1 *,
                                                  void **, uint32_t *);
    void (STDMETHODCALLTYPE *TransitionSurfaceLayout)(
        TRITON_VK_INTEROP_DEVICE1 *, TRITON_VK_INTEROP_SURFACE *,
        const void *, uint32_t, uint32_t);
    void (STDMETHODCALLTYPE *FlushRenderingCommands)(
        TRITON_VK_INTEROP_DEVICE1 *);
    void (STDMETHODCALLTYPE *LockSubmissionQueue)(
        TRITON_VK_INTEROP_DEVICE1 *);
    void (STDMETHODCALLTYPE *ReleaseSubmissionQueue)(
        TRITON_VK_INTEROP_DEVICE1 *);
    void (STDMETHODCALLTYPE *GetSubmissionQueue1)(
        TRITON_VK_INTEROP_DEVICE1 *, void **, uint32_t *, uint32_t *);
    HRESULT (STDMETHODCALLTYPE *CreateTexture2DFromVkImage)(
        TRITON_VK_INTEROP_DEVICE1 *, const D3D11_TEXTURE2D_DESC1 *,
        TRITON_VK_IMAGE, ID3D11Texture2D **);
    HRESULT (STDMETHODCALLTYPE *CreateTexture2DFromD3DKMTAllocation)(
        TRITON_VK_INTEROP_DEVICE1 *, const D3D11_TEXTURE2D_DESC1 *, UINT,
        ID3D11Texture2D **);
    HRESULT (STDMETHODCALLTYPE *CreateTexture2DFromNtShareHandle)(
        TRITON_VK_INTEROP_DEVICE1 *, const D3D11_TEXTURE2D_DESC1 *, HANDLE,
        ID3D11Texture2D **);
} TRITON_VK_INTEROP_DEVICE1_VTBL;

struct TRITON_VK_INTEROP_DEVICE1 {
    const TRITON_VK_INTEROP_DEVICE1_VTBL *lpVtbl;
};

typedef struct TRITON_VK_INTEROP_SURFACE_VTBL {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(TRITON_VK_INTEROP_SURFACE *,
                                                 REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(TRITON_VK_INTEROP_SURFACE *);
    ULONG (STDMETHODCALLTYPE *Release)(TRITON_VK_INTEROP_SURFACE *);
    HRESULT (STDMETHODCALLTYPE *GetDevice)(TRITON_VK_INTEROP_SURFACE *,
                                            TRITON_VK_INTEROP_DEVICE **);
    HRESULT (STDMETHODCALLTYPE *GetVulkanImageInfo)(
        TRITON_VK_INTEROP_SURFACE *, TRITON_VK_IMAGE *, uint32_t *, void *);
} TRITON_VK_INTEROP_SURFACE_VTBL;

struct TRITON_VK_INTEROP_SURFACE {
    const TRITON_VK_INTEROP_SURFACE_VTBL *lpVtbl;
};

typedef void *(WINAPI *PFN_TRITON_VK_GET_DEVICE_PROC_ADDR)(
    void *, const char *);
typedef void (WINAPI *PFN_TRITON_VK_GET_IMAGE_MEMORY_REQUIREMENTS)(
    void *, TRITON_VK_IMAGE, TRITON_VK_MEMORY_REQUIREMENTS *);
typedef void (WINAPI *PFN_TRITON_VK_GET_IMAGE_SUBRESOURCE_LAYOUT)(
    void *, TRITON_VK_IMAGE, const TRITON_VK_IMAGE_SUBRESOURCE *,
    TRITON_VK_SUBRESOURCE_LAYOUT *);

static const GUID TRITON_IID_IDXGIVkInteropSurface = {
    0x5546cf8c, 0x77e7, 0x4341,
    {0xb0, 0x5d, 0x8d, 0x4d, 0x50, 0x00, 0xe7, 0x7d}
};

static const GUID TRITON_IID_IDXGIVkInteropDevice1 = {
    0xe2ef5fa5, 0xdc21, 0x4af7,
    {0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x24}
};

typedef struct TRITON_SHARED_TEXTURE_METADATA {
    UINT Width;
    UINT Height;
    UINT MipLevels;
    UINT ArraySize;
    DXGI_FORMAT Format;
    DXGI_SAMPLE_DESC SampleDesc;
    D3D11_USAGE Usage;
    UINT BindFlags;
    UINT CPUAccessFlags;
    UINT MiscFlags;
    D3D11_TEXTURE_LAYOUT TextureLayout;
} TRITON_SHARED_TEXTURE_METADATA;

_Static_assert(sizeof(TRITON_VK_MEMORY_REQUIREMENTS) == 24u,
               "Vulkan memory-requirements ABI drift");
_Static_assert(sizeof(TRITON_VK_IMAGE_SUBRESOURCE) == 12u,
               "Vulkan image-subresource ABI drift");
_Static_assert(sizeof(TRITON_VK_SUBRESOURCE_LAYOUT) == 40u,
               "Vulkan subresource-layout ABI drift");
_Static_assert(sizeof(TRITON_SHARED_TEXTURE_METADATA) == 48u,
               "DXVK shared-texture metadata ABI drift");

#define TRITON_IOCTL_SHARED_GPU_RESOURCE_SET_METADATA \
    CTL_CODE(FILE_DEVICE_VIDEO, 4, METHOD_BUFFERED, FILE_WRITE_ACCESS)

SIZE_T APIENTRY
tritonCalcPrivateResourceSize(D3D10DDI_HDEVICE hDevice,
                              const D3D11DDIARG_CREATERESOURCE *pArgs)
{
    (void)hDevice;
    (void)pArgs;
    return sizeof(TRITON_RESOURCE);
}

SIZE_T APIENTRY
tritonCalcPrivateOpenedResourceSize(D3D10DDI_HDEVICE hDevice,
                                    const D3D10DDIARG_OPENRESOURCE *pArgs)
{
    (void)hDevice;
    (void)pArgs;
    return sizeof(TRITON_RESOURCE);
}

static void
tritonTranslateUsage(const D3D11DDIARG_CREATERESOURCE *a,
                     D3D11_USAGE *usage, UINT *cpu, UINT *bind, UINT *misc)
{
    UINT b = 0;
    UINT m = 0;

    switch (a->Usage) {
    case D3D10_DDI_USAGE_IMMUTABLE: *usage = D3D11_USAGE_IMMUTABLE; break;
    case D3D10_DDI_USAGE_DYNAMIC:   *usage = D3D11_USAGE_DYNAMIC; break;
    case D3D10_DDI_USAGE_STAGING:   *usage = D3D11_USAGE_STAGING; break;
    default:                        *usage = D3D11_USAGE_DEFAULT; break;
    }

    *cpu = 0;
    if (a->MapFlags & D3D10_DDI_CPU_ACCESS_READ)
        *cpu |= D3D11_CPU_ACCESS_READ;
    if (a->MapFlags & D3D10_DDI_CPU_ACCESS_WRITE)
        *cpu |= D3D11_CPU_ACCESS_WRITE;

    if (a->BindFlags & D3D10_DDI_BIND_VERTEX_BUFFER)   b |= D3D11_BIND_VERTEX_BUFFER;
    if (a->BindFlags & D3D10_DDI_BIND_INDEX_BUFFER)    b |= D3D11_BIND_INDEX_BUFFER;
    if (a->BindFlags & D3D10_DDI_BIND_CONSTANT_BUFFER) b |= D3D11_BIND_CONSTANT_BUFFER;
    if (a->BindFlags & D3D10_DDI_BIND_SHADER_RESOURCE) b |= D3D11_BIND_SHADER_RESOURCE;
    if (a->BindFlags & D3D10_DDI_BIND_STREAM_OUTPUT)   b |= D3D11_BIND_STREAM_OUTPUT;
    if (a->BindFlags & D3D10_DDI_BIND_RENDER_TARGET)   b |= D3D11_BIND_RENDER_TARGET;
    if (a->BindFlags & D3D10_DDI_BIND_DEPTH_STENCIL)   b |= D3D11_BIND_DEPTH_STENCIL;
    if (a->BindFlags & D3D11_DDI_BIND_UNORDERED_ACCESS) b |= D3D11_BIND_UNORDERED_ACCESS;
    if (a->BindFlags & D3D11_DDI_BIND_DECODER)          b |= D3D11_BIND_DECODER;
    if (a->BindFlags & D3D11_DDI_BIND_VIDEO_ENCODER)    b |= D3D11_BIND_VIDEO_ENCODER;

    if (a->MiscFlags & D3D10_DDI_RESOURCE_AUTO_GEN_MIP_MAP)
        m |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (a->MiscFlags & D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS)
        m |= D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    if (a->MiscFlags & D3D11_DDI_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS)
        m |= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (a->MiscFlags & D3D11_DDI_RESOURCE_MISC_BUFFER_STRUCTURED)
        m |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    if (a->MiscFlags & D3D11_DDI_RESOURCE_MISC_RESOURCE_CLAMP)
        m |= D3D11_RESOURCE_MISC_RESOURCE_CLAMP;

    *bind = b;
    *misc = m;
}

static BOOL
tritonDxgiToD3dFormat(DXGI_FORMAT format, uint32_t *out)
{
    if (out == NULL)
        return FALSE;
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        *out = (uint32_t)D3DDDIFMT_A8R8G8B8;
        return TRUE;
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        *out = (uint32_t)D3DDDIFMT_X8R8G8B8;
        return TRUE;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        *out = (uint32_t)D3DDDIFMT_A8B8G8R8;
        return TRUE;
    default:
        return FALSE;
    }
}

static DXGI_FORMAT
tritonD3dToDxgiFormat(uint32_t format)
{
    switch ((D3DDDIFORMAT)format) {
    case D3DDDIFMT_A8R8G8B8: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case D3DDDIFMT_X8R8G8B8: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case D3DDDIFMT_A8B8G8R8: return DXGI_FORMAT_R8G8B8A8_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

static void
tritonBuildSharedMetadata(const D3D11_TEXTURE2D_DESC *desc,
                          TRITON_SHARED_TEXTURE_METADATA *metadata)
{
    memset(metadata, 0, sizeof(*metadata));
    metadata->Width = desc->Width;
    metadata->Height = desc->Height;
    metadata->MipLevels = desc->MipLevels;
    metadata->ArraySize = desc->ArraySize;
    metadata->Format = desc->Format;
    metadata->SampleDesc = desc->SampleDesc;
    metadata->Usage = desc->Usage;
    metadata->BindFlags = desc->BindFlags;
    metadata->CPUAccessFlags = desc->CPUAccessFlags;
    metadata->MiscFlags = desc->MiscFlags;
    metadata->TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;
}

static BOOL
tritonSetSharedMetadata(HANDLE handle,
                        const TRITON_SHARED_TEXTURE_METADATA *metadata)
{
    DWORD returned = 0;

    return handle != NULL && handle != INVALID_HANDLE_VALUE &&
           metadata != NULL &&
           DeviceIoControl(handle,
                           TRITON_IOCTL_SHARED_GPU_RESOURCE_SET_METADATA,
                           (void *)metadata, (DWORD)sizeof(*metadata),
                           NULL, 0, &returned, NULL);
}

static BOOL
tritonShareKmObject(D3DKMT_HANDLE object, HANDLE *out_handle)
{
    OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    if (object == 0 || out_handle == NULL)
        return FALSE;
    *out_handle = NULL;
    InitializeObjectAttributes(&attributes, NULL, 0, NULL, NULL);
    status = D3DKMTShareObjects(1, &object, &attributes, GENERIC_ALL,
                               out_handle);
    if (status < 0 || *out_handle == NULL ||
        *out_handle == INVALID_HANDLE_VALUE)
        TR_LOG("external: ShareObjects object=%u status=0x%08lx handle=%p last=%lu",
               (unsigned)object, (unsigned long)status, *out_handle,
               (unsigned long)GetLastError());
    return status >= 0 && *out_handle != NULL &&
           *out_handle != INVALID_HANDLE_VALUE;
}

static BOOL
tritonMeasureTextureObject(PTRITON_DEVICE pD,
                           ID3D11Texture2D *texture,
                           uint64_t *out_size,
                           TRITON_VK_SUBRESOURCE_LAYOUT *out_layout)
{
    TRITON_VK_INTEROP_SURFACE *surface = NULL;
    TRITON_VK_INTEROP_DEVICE *device = NULL;
    HMODULE loader;
    void *vk_device = NULL;
    TRITON_VK_IMAGE image = 0;
    TRITON_VK_MEMORY_REQUIREMENTS requirements;
    TRITON_VK_IMAGE_SUBRESOURCE subresource;
    TRITON_VK_SUBRESOURCE_LAYOUT layout;
    PFN_TRITON_VK_GET_DEVICE_PROC_ADDR gdpa = NULL;
    PFN_TRITON_VK_GET_IMAGE_MEMORY_REQUIREMENTS get_requirements = NULL;
    PFN_TRITON_VK_GET_IMAGE_SUBRESOURCE_LAYOUT get_layout = NULL;
    HRESULT hr;
    BOOL ok = FALSE;
    union {
        FARPROC source;
        PFN_TRITON_VK_GET_DEVICE_PROC_ADDR target;
    } gdpa_cast;
    union {
        void *source;
        PFN_TRITON_VK_GET_IMAGE_MEMORY_REQUIREMENTS target;
    } requirements_cast;
    union {
        void *source;
        PFN_TRITON_VK_GET_IMAGE_SUBRESOURCE_LAYOUT target;
    } layout_cast;

    if (pD == NULL || pD->pDev1 == NULL || texture == NULL ||
        out_size == NULL)
        return FALSE;
    *out_size = 0;
    if (out_layout != NULL)
        memset(out_layout, 0, sizeof(*out_layout));
    hr = ID3D11Texture2D_QueryInterface(
        texture, &TRITON_IID_IDXGIVkInteropSurface, (void **)&surface);
    if (FAILED(hr) || surface == NULL) {
        TR_LOG("external: measure interop surface failed hr=0x%08lx surface=%p",
               (unsigned long)hr, surface);
        goto done;
    }
    hr = surface->lpVtbl->GetDevice(surface, &device);
    if (FAILED(hr) || device == NULL) {
        TR_LOG("external: measure interop device failed hr=0x%08lx device=%p",
               (unsigned long)hr, device);
        goto done;
    }
    hr = surface->lpVtbl->GetVulkanImageInfo(surface, &image, NULL, NULL);
    if (FAILED(hr) || image == 0) {
        TR_LOG("external: measure image failed hr=0x%08lx image=0x%llx",
               (unsigned long)hr, (unsigned long long)image);
        goto done;
    }
    device->lpVtbl->GetVulkanHandles(device, NULL, NULL, &vk_device);
    if (vk_device == NULL) {
        TR_LOG("external: measure returned no Vulkan device");
        goto done;
    }
    /* DXVK's VkDevice is a loader dispatch handle. Calling an ICD entry point
     * directly with it makes the ICD interpret the loader object as its own
     * vk_device and trips vk_object's type assertion. Resolve the device
     * command through the already-loaded Vulkan loader so it unwraps the
     * dispatchable handle before entering Honeykrisp. */
    loader = GetModuleHandleA("vulkan-1.dll");
    if (loader == NULL) {
        TR_LOG("external: Vulkan loader module is absent last=%lu",
               (unsigned long)GetLastError());
        goto done;
    }
    gdpa_cast.source = GetProcAddress(loader, "vkGetDeviceProcAddr");
    gdpa = gdpa_cast.target;
    if (gdpa == NULL) {
        TR_LOG("external: vkGetDeviceProcAddr is absent last=%lu",
               (unsigned long)GetLastError());
        goto done;
    }
    requirements_cast.source =
        gdpa(vk_device, "vkGetImageMemoryRequirements");
    get_requirements = requirements_cast.target;
    if (get_requirements == NULL) {
        TR_LOG("external: vkGetImageMemoryRequirements is absent");
        goto done;
    }
    if (out_layout != NULL) {
        layout_cast.source =
            gdpa(vk_device, "vkGetImageSubresourceLayout");
        get_layout = layout_cast.target;
        if (get_layout == NULL) {
            TR_LOG("external: vkGetImageSubresourceLayout is absent");
            goto done;
        }
    }
    memset(&requirements, 0, sizeof(requirements));
    get_requirements(vk_device, image, &requirements);
    if (requirements.size == 0u || requirements.alignment == 0u ||
        requirements.alignment > AGXW_WDDM_LARGE_PAGE_SIZE ||
        requirements.size > (uint64_t)SIZE_MAX) {
        TR_LOG("external: invalid requirements size=%llu align=%llu bits=0x%x",
               (unsigned long long)requirements.size,
               (unsigned long long)requirements.alignment,
               (unsigned)requirements.memoryTypeBits);
        goto done;
    }
    TR_LOG("external: measured image=0x%llx size=%llu align=%llu bits=0x%x",
           (unsigned long long)image,
           (unsigned long long)requirements.size,
           (unsigned long long)requirements.alignment,
           (unsigned)requirements.memoryTypeBits);
    *out_size = requirements.size;
    if (out_layout != NULL) {
        memset(&subresource, 0, sizeof(subresource));
        memset(&layout, 0, sizeof(layout));
        subresource.aspectMask = 1u; /* VK_IMAGE_ASPECT_COLOR_BIT */
        get_layout(vk_device, image, &subresource, &layout);
        TR_LOG("external: linear layout offset=%llu size=%llu row=%llu array=%llu depth=%llu",
               (unsigned long long)layout.offset,
               (unsigned long long)layout.size,
               (unsigned long long)layout.rowPitch,
               (unsigned long long)layout.arrayPitch,
               (unsigned long long)layout.depthPitch);
        *out_layout = layout;
    }
    ok = TRUE;

done:
    if (device != NULL)
        device->lpVtbl->Release(device);
    if (surface != NULL)
        surface->lpVtbl->Release(surface);
    return ok;
}

static BOOL
tritonMeasureExternalTexture(PTRITON_DEVICE pD,
                             const D3D11_TEXTURE2D_DESC *desc,
                             uint64_t *out_size,
                             TRITON_VK_SUBRESOURCE_LAYOUT *out_layout)
{
    ID3D11Texture2D *probe = NULL;
    HRESULT hr;
    BOOL ok;

    if (pD == NULL || pD->pDev1 == NULL || desc == NULL || out_size == NULL)
        return FALSE;
    *out_size = 0;
    if (out_layout != NULL)
        memset(out_layout, 0, sizeof(*out_layout));
    hr = ID3D11Device1_CreateTexture2D(pD->pDev1, desc, NULL, &probe);
    if (FAILED(hr) || probe == NULL) {
        TR_LOG("external: measure CreateTexture2D failed hr=0x%08lx texture=%p",
               (unsigned long)hr, probe);
        return FALSE;
    }
    ok = tritonMeasureTextureObject(pD, probe, out_size, out_layout);
    ID3D11Texture2D_Release(probe);
    return ok;
}

static HRESULT
tritonOpenLocalAllocationTexture(PTRITON_DEVICE pD,
                                 const D3D11_TEXTURE2D_DESC *desc,
                                 D3DKMT_HANDLE allocation,
                                 ID3D11Resource **out_resource)
{
    TRITON_VK_INTEROP_DEVICE1 *interop = NULL;
    ID3D11Texture2D *texture = NULL;
    D3D11_TEXTURE2D_DESC1 desc1;
    HRESULT hr;

    if (pD == NULL || pD->pDev1 == NULL || desc == NULL || allocation == 0u ||
        out_resource == NULL)
        return E_INVALIDARG;
    *out_resource = NULL;
    hr = ID3D11Device1_QueryInterface(
        pD->pDev1, &TRITON_IID_IDXGIVkInteropDevice1, (void **)&interop);
    if (FAILED(hr) || interop == NULL) {
        TR_LOG("external: local allocation interop QI failed hr=0x%08lx",
               (unsigned long)hr);
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }

    memset(&desc1, 0, sizeof(desc1));
    desc1.Width = desc->Width;
    desc1.Height = desc->Height;
    desc1.MipLevels = desc->MipLevels;
    desc1.ArraySize = desc->ArraySize;
    desc1.Format = desc->Format;
    desc1.SampleDesc = desc->SampleDesc;
    desc1.Usage = desc->Usage;
    desc1.BindFlags = desc->BindFlags;
    desc1.CPUAccessFlags = desc->CPUAccessFlags;
    desc1.MiscFlags = (desc->MiscFlags | D3D11_RESOURCE_MISC_SHARED) &
                      ~(D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                        D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
    desc1.TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;
    hr = interop->lpVtbl->CreateTexture2DFromD3DKMTAllocation(
        interop, &desc1, allocation, &texture);
    TR_LOG("external: local allocation import=%u hr=0x%08lx texture=%p",
           (unsigned)allocation, (unsigned long)hr, texture);
    interop->lpVtbl->Release(interop);
    if (SUCCEEDED(hr) && texture != NULL)
        *out_resource = (ID3D11Resource *)texture;
    return FAILED(hr) ? hr :
           (*out_resource != NULL ? S_OK : E_OUTOFMEMORY);
}

/*
 * Open a SHARED kernel resource into the renamed-DXVK/Honeykrisp device
 * through the one cross-device aliasing dxgkrnl permits.
 *
 * The tagged local-allocation import above cannot work for this: the
 * hAllocation delivered by the runtime is scoped to the D3DKMT device that
 * created it, so every MakeResident/UpdateGpuVirtualAddress Honeykrisp
 * issues through its own device is refused by dxgkrnl before the KMD is
 * consulted (measured 45/45 on hardware). A resource share is different:
 * D3DKMTShareObjects mints an NT handle from the hKMResource this DDI
 * already receives, and Honeykrisp opens that handle into its own device
 * with QueryResourceInfoFromNtHandle/OpenResourceFromNtHandle, gaining its
 * own device-scoped handle to the same pixel store. No second copy, and
 * lifetime is refcounted by dxgkrnl: the runtime keeps its reference, the
 * DXVK texture owns only the reference its open created.
 */
static HRESULT
tritonOpenNtShareTexture(PTRITON_DEVICE pD, const D3D11_TEXTURE2D_DESC *desc,
                         D3DKMT_HANDLE hKMResource,
                         ID3D11Resource **out_resource)
{
    TRITON_VK_INTEROP_DEVICE1 *interop = NULL;
    ID3D11Texture2D *texture = NULL;
    HANDLE nt_handle = NULL;
    D3D11_TEXTURE2D_DESC1 desc1;
    HRESULT hr;

    if (pD == NULL || pD->pDev1 == NULL || desc == NULL || hKMResource == 0u ||
        out_resource == NULL)
        return E_INVALIDARG;
    *out_resource = NULL;
    if (!tritonShareKmObject(hKMResource, &nt_handle))
        return HRESULT_FROM_WIN32(GetLastError());

    hr = ID3D11Device1_QueryInterface(
        pD->pDev1, &TRITON_IID_IDXGIVkInteropDevice1, (void **)&interop);
    if (FAILED(hr) || interop == NULL) {
        TR_LOG("external: NT share interop QI failed hr=0x%08lx",
               (unsigned long)hr);
        CloseHandle(nt_handle);
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }

    memset(&desc1, 0, sizeof(desc1));
    desc1.Width = desc->Width;
    desc1.Height = desc->Height;
    desc1.MipLevels = desc->MipLevels;
    desc1.ArraySize = desc->ArraySize;
    desc1.Format = desc->Format;
    desc1.SampleDesc = desc->SampleDesc;
    desc1.Usage = desc->Usage;
    desc1.BindFlags = desc->BindFlags;
    desc1.CPUAccessFlags = desc->CPUAccessFlags;
    desc1.MiscFlags = (desc->MiscFlags | D3D11_RESOURCE_MISC_SHARED |
                       D3D11_RESOURCE_MISC_SHARED_NTHANDLE) &
                      ~D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    desc1.TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;
    hr = interop->lpVtbl->CreateTexture2DFromNtShareHandle(
        interop, &desc1, nt_handle, &texture);
    TR_LOG("external: NT share import resource=%u hr=0x%08lx texture=%p",
           (unsigned)hKMResource, (unsigned long)hr, texture);
    interop->lpVtbl->Release(interop);
    /* The Vulkan import consumes the handle synchronously and does not take
     * ownership; the opened kernel reference lives in the texture. */
    CloseHandle(nt_handle);
    if (SUCCEEDED(hr) && texture != NULL)
        *out_resource = (ID3D11Resource *)texture;
    return FAILED(hr) ? hr :
           (*out_resource != NULL ? S_OK : E_OUTOFMEMORY);
}

static HRESULT
tritonOpenAliasedTexture(PTRITON_DEVICE pD, HANDLE shared_handle,
                         const TRITON_SHARED_TEXTURE_METADATA *metadata,
                         ID3D11Resource **out_resource)
{
    ID3D11Texture2D *texture = NULL;
    HRESULT hr;

    if (pD == NULL || pD->pDev1 == NULL || metadata == NULL ||
        out_resource == NULL)
        return E_INVALIDARG;
    *out_resource = NULL;
    if (!tritonSetSharedMetadata(shared_handle, metadata)) {
        const DWORD error = GetLastError();
        TR_LOG("external: SetSharedMetadata handle=%p failed last=%lu",
               shared_handle, (unsigned long)error);
        return HRESULT_FROM_WIN32(error);
    }
    hr = ID3D11Device1_OpenSharedResource1(
        pD->pDev1, shared_handle, &IID_ID3D11Texture2D, (void **)&texture);
    TR_LOG("external: OpenSharedResource1 handle=%p hr=0x%08lx texture=%p",
           shared_handle, (unsigned long)hr, texture);
    if (SUCCEEDED(hr) && texture != NULL)
        *out_resource = (ID3D11Resource *)texture;
    return FAILED(hr) ? hr :
           (*out_resource != NULL ? S_OK : E_OUTOFMEMORY);
}

static void
tritonDeallocateRuntimeResource(PTRITON_DEVICE pD, HANDLE hResource,
                                D3DKMT_HANDLE allocation)
{
    D3DDDICB_DEALLOCATE deallocate;

    if (pD == NULL || pD->KTCallbacks.pfnDeallocateCb == NULL ||
        (hResource == NULL && allocation == 0u))
        return;
    memset(&deallocate, 0, sizeof(deallocate));
    deallocate.hResource = hResource;
    if (hResource == NULL) {
        deallocate.NumAllocations = 1u;
        deallocate.HandleList = &allocation;
    }
    (void)pD->KTCallbacks.pfnDeallocateCb(
        pD->hRTDevice.handle, &deallocate);
}

static HRESULT
tritonCreateAliasedTexture2D(PTRITON_DEVICE pD,
                             const D3D11DDIARG_CREATERESOURCE *args,
                             D3D10DDI_HRTRESOURCE hRTResource,
                             PTRITON_RESOURCE resource,
                             D3D11_USAGE usage, UINT cpu, UINT bind,
                             UINT misc)
{
    D3D11_TEXTURE2D_DESC desc;
    struct agxw_resource_private resource_private;
    struct agxw_alloc_private allocation_private;
    D3DDDI_ALLOCATIONINFO2 info;
    D3DDDICB_ALLOCATE allocate;
    TRITON_VK_SUBRESOURCE_LAYOUT linear_layout;
    ID3D11Texture2D *scanout_texture = NULL;
    uint64_t allocation_size = 0;
    uint64_t scanout_row_bytes = 0;
    uint64_t scanout_used_bytes = 0;
    uint32_t d3d_format;
    BOOL primary;
    BOOL presentable;
    BOOL linear_candidate;
    BOOL linear_scanout = FALSE;
    HRESULT import_hr;
    HRESULT hr;

    if (pD == NULL || args == NULL || resource == NULL ||
        pD->KTCallbacks.pfnAllocateCb == NULL ||
        args->ResourceDimension != D3D10DDIRESOURCE_TEXTURE2D ||
        args->pMipInfoList == NULL || args->pInitialDataUP != NULL ||
        args->MipLevels != 1u || args->ArraySize != 1u ||
        args->SampleDesc.Count != 1u || args->SampleDesc.Quality != 0u ||
        usage != D3D11_USAGE_DEFAULT || cpu != 0u ||
        !tritonDxgiToD3dFormat(args->Format, &d3d_format))
        return DXGI_ERROR_UNSUPPORTED;

    primary = args->pPrimaryDesc != NULL &&
        (args->BindFlags & D3D10_DDI_BIND_PRESENT) != 0u;
    presentable = primary;

    memset(&desc, 0, sizeof(desc));
    desc.Width = resource->Width;
    desc.Height = resource->Height;
    desc.MipLevels = 1u;
    desc.ArraySize = 1u;
    desc.Format = args->Format;
    desc.SampleDesc = args->SampleDesc;
    desc.Usage = usage;
    desc.BindFlags = bind;
    desc.CPUAccessFlags = 0u;
    desc.MiscFlags = (misc | D3D11_RESOURCE_MISC_SHARED) &
                     ~(D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                       D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
    if (desc.Width == 0u || desc.Height == 0u)
        return DXGI_ERROR_UNSUPPORTED;

    /* Only the exact packed BGRA primary can become a direct scanout image.
     *
     * SCANOUT-DONOR ADOPTION: create the REAL Honeykrisp-backed image FIRST
     * and keep it.  The rebuilt ICD marks its BO AGXW_ALLOC_SCANOUT_DONOR, so
     * the pfnAllocateCb below -- issued with AGXW_ALLOC_ADOPT_EXISTING by this
     * same thread immediately afterwards -- makes the KMD scan that BO's
     * physical pages out whenever this primary is the VidPn source.  No
     * cross-device import is involved anywhere: the tagged local import is
     * refused 242/242 (allocation handles are device-scoped) and dxgkrnl
     * refuses to mint an NT share from a bare allocation handle
     * (0xc000000d), so the KMD-side join is the only route by which DWM's
     * rendering and the scanned-out memory can be the same bytes.  The Vulkan
     * subresource layout is still verified rather than inferred from width;
     * a format/layout miss releases the image and retains the
     * correctness-first staging/Lock2 fallback. */
    linear_candidate = primary &&
        (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
         desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
         desc.Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
         desc.Format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB);
    if (linear_candidate) {
        scanout_row_bytes = (uint64_t)desc.Width * 4u;
        if (desc.Height > UINT64_MAX / scanout_row_bytes)
            return DXGI_ERROR_UNSUPPORTED;
        scanout_used_bytes = scanout_row_bytes * (uint64_t)desc.Height;
        desc.MiscFlags |= TRITON_D3D11_MISC_LINEAR_EXPORT;
        memset(&linear_layout, 0, sizeof(linear_layout));
        import_hr = ID3D11Device1_CreateTexture2D(
            pD->pDev1, &desc, NULL, &scanout_texture);
        if (FAILED(import_hr) || scanout_texture == NULL) {
            TR_LOG("external: scanout texture create failed hr=0x%08lx",
                   (unsigned long)import_hr);
            scanout_texture = NULL;
        }
        if (scanout_texture != NULL &&
            tritonMeasureTextureObject(
                pD, scanout_texture, &allocation_size, &linear_layout) &&
            linear_layout.offset == 0u &&
            linear_layout.rowPitch == scanout_row_bytes &&
            linear_layout.size >= scanout_used_bytes &&
            allocation_size >= scanout_used_bytes &&
            linear_layout.size <= allocation_size) {
            linear_scanout = TRUE;
            TR_LOG("external: linear probe HIT %ux%u pitch=%llu size=%llu alloc=%llu",
                   (unsigned)desc.Width, (unsigned)desc.Height,
                   (unsigned long long)linear_layout.rowPitch,
                   (unsigned long long)linear_layout.size,
                   (unsigned long long)allocation_size);
        } else {
            /* Log the measured numbers, not just the verdict. Which of the
             * five conditions failed decides whether this is a pitch padding
             * problem, an offset problem or a sizing problem -- and a bare
             * "unavailable" sent me guessing once already. */
            TR_LOG("external: linear probe MISS %ux%u fmt=%u want_pitch=%llu "
                   "got_pitch=%llu offset=%llu layout_size=%llu alloc_size=%llu "
                   "used=%llu",
                   (unsigned)desc.Width, (unsigned)desc.Height,
                   (unsigned)desc.Format,
                   (unsigned long long)scanout_row_bytes,
                   (unsigned long long)linear_layout.rowPitch,
                   (unsigned long long)linear_layout.offset,
                   (unsigned long long)linear_layout.size,
                   (unsigned long long)allocation_size,
                   (unsigned long long)scanout_used_bytes);
            TR_LOG("external: tight linear scanout unavailable %ux%u fmt=%u; retaining CPU fallback",
                   (unsigned)desc.Width, (unsigned)desc.Height,
                   (unsigned)desc.Format);
            if (scanout_texture != NULL) {
                ID3D11Texture2D_Release(scanout_texture);
                scanout_texture = NULL;
            }
            desc.MiscFlags &= ~TRITON_D3D11_MISC_LINEAR_EXPORT;
            allocation_size = 0u;
        }
    }
    if (!linear_scanout &&
        !tritonMeasureExternalTexture(pD, &desc, &allocation_size, NULL))
        return DXGI_ERROR_UNSUPPORTED;

    memset(&allocation_private, 0, sizeof(allocation_private));
    allocation_private.version = AGXW_ALLOC_PRIVATE_VERSION;
    allocation_private.struct_size = sizeof(allocation_private);
    allocation_private.size = allocation_size;
    /* A primary allocation may not be returned Cached by the KMD.  Omit the
     * WRITEBACK request for scanout primaries; the resulting write-combined
     * aperture is still CPU-visible for the bounded staging copy below. */
    allocation_private.flags = AGXW_ALLOC_SHAREABLE |
        (primary ? AGXW_ALLOC_PRIMARY : 0u) |
        (primary ? 0u : AGXW_ALLOC_WRITEBACK) |
        (linear_scanout ? AGXW_ALLOC_ADOPT_EXISTING : 0u);
    allocation_private.align_log2 = AGXW_WDDM_LARGE_PAGE_BITS;
    if (agxw_standard_desc_pack(desc.Width, desc.Height, d3d_format,
                                &allocation_private.reserved) != 0)
        return DXGI_ERROR_UNSUPPORTED;

    memset(&info, 0, sizeof(info));
    info.pPrivateDriverData = &allocation_private;
    info.PrivateDriverDataSize = sizeof(allocation_private);
    info.Flags.Primary = primary ? 1u : 0u;
    if (primary) {
        info.VidPnSourceId = args->pPrimaryDesc->VidPnSourceId;
        args->pPrimaryDesc->DriverFlags = 0u;
    }
    memset(&resource_private, 0, sizeof(resource_private));
    resource_private.version = AGXW_RESOURCE_PRIVATE_VERSION;
    resource_private.struct_size = sizeof(resource_private);
    resource_private.allocation_count = 1u;
    memset(&allocate, 0, sizeof(allocate));
    /* Keep the one-allocation resource contract explicit even though the
     * present alias consumes hAllocation directly. The runtime remains the
     * sole owner and pfnDeallocateCb receives the same hRTResource. */
    allocate.pPrivateDriverData = &resource_private;
    allocate.PrivateDriverDataSize = sizeof(resource_private);
    allocate.hResource = hRTResource.handle;
    allocate.NumAllocations = 1u;
    allocate.pAllocationInfo2 = &info;
    hr = pD->KTCallbacks.pfnAllocateCb(
        pD->hRTDevice.handle, &allocate);
    TR_LOG("external: AllocateCb %ux%u size=%llu hr=0x%08lx hRT=%p resource=%u allocation=%u",
           (unsigned)desc.Width, (unsigned)desc.Height,
           (unsigned long long)allocation_size, (unsigned long)hr,
           hRTResource.handle,
           (unsigned)allocate.hKMResource, (unsigned)info.hAllocation);
    /*
     * hKMResource being zero is NOT a failure.
     *
     * Measured on hardware: every external texture creation logged
     * "hr=0x00000000 ... resource=0 allocation=<valid>" -- pfnAllocateCb
     * succeeded and returned a good allocation handle while the runtime minted
     * no KM *resource* handle. Treating that as fatal aborted every shared
     * texture DWM and LogonUI ever created, before a single import was even
     * attempted, which is why "create flags" and "local allocation import"
     * never appeared once in 56k lines of UMD log. The compositor then had
     * nowhere to put its output and our scanout surface stayed all-zero
     * (byte_or=0x00) while the display path itself measured perfect.
     *
     * Nothing on the import path needs hKMResource: it aliases info.hAllocation
     * directly. The field is only meaningful to the cross-process share route,
     * which cannot work on Windows anyway, so carry the zero forward.
     */
    if (FAILED(hr) || info.hAllocation == 0u) {
        if (SUCCEEDED(hr))
            tritonDeallocateRuntimeResource(
                pD, hRTResource.handle, info.hAllocation);
        /* FAIL CLOSED for the adopted scanout path: the KMD refused to pair
         * this primary with the donor image (see enum
         * agxw_adopt_failure_reason in the KMD diagnostics).  Retrying
         * without adoption would recreate the architecturally dead
         * CPU-copy-at-Present primary -- a surface dxgkrnl scans out
         * directly with no Present call to hook -- so the create fails
         * instead and the compositor retries visibly. */
        if (scanout_texture != NULL) {
            TR_LOG("external: adopt scanout REFUSED hr=0x%08lx allocation=%u",
                   (unsigned long)hr, (unsigned)info.hAllocation);
            ID3D11Texture2D_Release(scanout_texture);
            scanout_texture = NULL;
        }
        return FAILED(hr) ? hr : E_FAIL;
    }

    TR_LOG("external: create flags bind=0x%08x misc=0x%08x primary=%u presentable=%u",
           (unsigned)args->BindFlags, (unsigned)args->MiscFlags,
           args->pPrimaryDesc != NULL ? 1u : 0u,
           presentable ? 1u : 0u);
    /* An adopted primary needs no import at all: the DXVK texture created
     * above IS the render target, and the KMD already joined its physical
     * pages to the runtime allocation this create just made. */
    if (linear_scanout) {
        resource->pResource = (ID3D11Resource *)scanout_texture;
        scanout_texture = NULL;
        hr = S_OK;
    } else
    /* Non-primary shared resources retain their ordinary optimal local
     * import attempt and its NT-share/staging fallbacks. */
    if (!primary) {
        hr = tritonOpenLocalAllocationTexture(
            pD, &desc, info.hAllocation, &resource->pResource);
        /*
         * The tagged local import is refused for every create: a D3DKMT
         * allocation handle is scoped to the device that made it, and this one
         * belongs to the outer runtime's device while honeykrisp issues
         * MakeResident/UpdateGpuVirtualAddress against its own. Measured
         * 242/242 hr=0x80070057.
         *
         * The NT share route does work -- it is how the open path was fixed,
         * 26/26 hr=0. It needs a shareable kernel object, and pfnAllocateCb
         * hands back hKMResource=0 here, so try the ALLOCATION handle itself.
         * If D3DKMTShareObjects refuses a bare allocation the log says so and
         * we are exactly where we were; if it accepts one, the create path
         * gets the same zero-copy aliasing the open path already has.
         */
        if (FAILED(hr) || resource->pResource == NULL) {
            HRESULT nt_hr = tritonOpenNtShareTexture(
                pD, &desc, info.hAllocation, &resource->pResource);
            TR_LOG("external: create via NT share allocation=%u hr=0x%08lx",
                   (unsigned)info.hAllocation, (unsigned long)nt_hr);
            if (SUCCEEDED(nt_hr) && resource->pResource != NULL)
                hr = nt_hr;
        }
    } else {
        resource->pResource = NULL;
        hr = DXGI_ERROR_UNSUPPORTED;
    }
    if (FAILED(hr) || resource->pResource == NULL) {
        D3D11_TEXTURE2D_DESC render_desc = desc;
        D3D11_TEXTURE2D_DESC staging_desc = desc;
        ID3D11Texture2D *render_texture = NULL;

        import_hr = FAILED(hr) ? hr : E_FAIL;
        resource->pResource = NULL;

        /* Primaries use the synchronized linear shadow model.  A non-primary
         * reaches this fallback only when its ordinary local import failed;
         * opening that fallback resource in another device remains fail-closed. */
        render_desc.MiscFlags &=
            ~(D3D11_RESOURCE_MISC_SHARED |
              D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
              D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
              TRITON_D3D11_MISC_LINEAR_EXPORT);
        hr = ID3D11Device1_CreateTexture2D(
            pD->pDev1, &render_desc, NULL, &render_texture);
        if (FAILED(hr) || render_texture == NULL)
            goto fail;

        staging_desc.Usage = D3D11_USAGE_STAGING;
        staging_desc.BindFlags = 0u;
        staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        staging_desc.MiscFlags = 0u;
        hr = ID3D11Device1_CreateTexture2D(
            pD->pDev1, &staging_desc, NULL, &resource->pPresentStaging);
        if (FAILED(hr) || resource->pPresentStaging == NULL) {
            ID3D11Texture2D_Release(render_texture);
            goto fail;
        }
        resource->pResource = (ID3D11Resource *)render_texture;
        resource->PresentAllocationSize = (SIZE_T)allocation_size;
        resource->UsesCpuPresentCopy = TRUE;
        TR_LOG("external: local import unavailable hr=0x%08lx; using CPU present copy allocation=%u",
               (unsigned long)import_hr, (unsigned)info.hAllocation);
    } else if (linear_scanout) {
        resource->PresentAllocationSize = (SIZE_T)allocation_size;
        resource->ScanoutRowPitch = (SIZE_T)scanout_row_bytes;
        resource->IsLinearScanout = TRUE;
        resource->UsesAdoptedScanout = TRUE;
        resource->UsesCpuPresentCopy = FALSE;
        TR_LOG("external: ADOPTED scanout allocation=%u bytes=%llu row=%llu",
               (unsigned)info.hAllocation,
               (unsigned long long)allocation_size,
               (unsigned long long)scanout_row_bytes);
    }

    resource->hKMResource = allocate.hKMResource;
    resource->hKMAllocation = info.hAllocation;
    resource->IsShared = TRUE;
    resource->OwnsKmResource = TRUE;
    resource->IsPresentable = presentable;
    return S_OK;

fail:
    resource->pResource = NULL;
    resource->pPresentStaging = NULL;
    resource->PresentAllocationSize = 0u;
    resource->UsesCpuPresentCopy = FALSE;
    resource->IsLinearScanout = FALSE;
    resource->ScanoutRowPitch = 0u;
    tritonDeallocateRuntimeResource(
        pD, hRTResource.handle, info.hAllocation);
    return FAILED(hr) ? hr : E_FAIL;
}

static D3D11_SUBRESOURCE_DATA *
tritonBuildInitData(const D3D11DDIARG_CREATERESOURCE *a)
{
    UINT arraySize;
    UINT count;
    D3D11_SUBRESOURCE_DATA *out;

    if (a->pInitialDataUP == NULL)
        return NULL;
    arraySize = a->ArraySize;
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE && arraySize == 0)
        arraySize = 6;
    if (a->MipLevels == 0 || arraySize == 0 ||
        a->MipLevels > UINT_MAX / arraySize)
        return NULL;
    count = a->MipLevels * arraySize;
    out = HeapAlloc(GetProcessHeap(), 0, count * sizeof(*out));
    if (out == NULL)
        return NULL;
    for (UINT i = 0; i < count; ++i) {
        out[i].pSysMem = a->pInitialDataUP[i].pSysMem;
        out[i].SysMemPitch = a->pInitialDataUP[i].SysMemPitch;
        out[i].SysMemSlicePitch = a->pInitialDataUP[i].SysMemSlicePitch;
    }
    return out;
}

static BOOL
tritonResourceNeedsExternalMemory(const D3D11DDIARG_CREATERESOURCE *a)
{
    /* 0x100/0x200 are reserved in the DDI enum for the D3D11 shared-keyed
     * mutex and GDI-compatible bits; the runtime can still pass them.  The
     * remote/restricted flags likewise imply externally visible storage. */
    const UINT externalMisc = D3D10_DDI_RESOURCE_MISC_SHARED |
                              0x00000100u | 0x00000200u |
                              D3D10_DDI_RESOURCE_MISC_REMOTE |
                              D3D11_1DDI_RESOURCE_MISC_RESTRICTED_CONTENT |
                              D3D11_1DDI_RESOURCE_MISC_RESTRICT_SHARED_RESOURCE_DRIVER;
    return (a->BindFlags & D3D10_DDI_BIND_PRESENT) != 0 ||
           (a->MiscFlags & externalMisc) != 0 ||
           a->pPrimaryDesc != NULL;
}

void APIENTRY
tritonCreateResource(D3D10DDI_HDEVICE hDevice,
                     const D3D11DDIARG_CREATERESOURCE *pArgs,
                     D3D10DDI_HRESOURCE hResource,
                     D3D10DDI_HRTRESOURCE hRTResource)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    D3D11_SUBRESOURCE_DATA *initial = NULL;
    D3D11_USAGE usage;
    UINT cpu, bind, misc;
    HRESULT hr = E_INVALIDARG;

    if (pD == NULL || pArgs == NULL || r == NULL || pD->pDev1 == NULL) {
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    memset(r, 0, sizeof(*r));
    r->hRTResource = hRTResource;
    r->Format = pArgs->Format;
    r->MipLevels = pArgs->MipLevels;
    r->ArraySize = pArgs->ArraySize;
    r->BindFlags = pArgs->BindFlags;
    r->MiscFlags = pArgs->MiscFlags;
    r->MapFlags = pArgs->MapFlags;
    r->Usage = pArgs->Usage;
    r->SampleDesc = pArgs->SampleDesc;
    r->ByteStride = pArgs->ByteStride;
    if (pArgs->pMipInfoList != NULL) {
        r->Width = pArgs->pMipInfoList[0].TexelWidth;
        r->Height = pArgs->pMipInfoList[0].TexelHeight;
        r->Depth = pArgs->pMipInfoList[0].TexelDepth;
    }

    tritonTranslateUsage(pArgs, &usage, &cpu, &bind, &misc);
    if (tritonResourceNeedsExternalMemory(pArgs)) {
        hr = tritonCreateAliasedTexture2D(
            pD, pArgs, hRTResource, r, usage, cpu, bind, misc);
        if (FAILED(hr)) {
            TR_LOG("CreateResource: aliased shared texture failed 0x%08lx",
                   hr);
            tritonSetError(pD, hr);
        } else {
            TR_LOG("CreateResource: aliased allocation=%u %ux%u fmt=%u",
                   (unsigned)r->hKMAllocation, (unsigned)r->Width,
                   (unsigned)r->Height, (unsigned)r->Format);
        }
        return;
    }

    initial = tritonBuildInitData(pArgs);
    if (pArgs->pInitialDataUP != NULL && initial == NULL) {
        tritonSetError(pD, E_OUTOFMEMORY);
        return;
    }

    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
    case D3D11DDIRESOURCE_BUFFEREX: {
        D3D11_BUFFER_DESC d = {0};
        ID3D11Buffer *buffer = NULL;
        d.ByteWidth = r->Width;
        d.Usage = usage;
        d.BindFlags = bind;
        d.CPUAccessFlags = cpu;
        d.MiscFlags = misc;
        d.StructureByteStride = r->ByteStride;
        hr = ID3D11Device1_CreateBuffer(pD->pDev1, &d, initial, &buffer);
        r->pResource = (ID3D11Resource *)buffer;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURE1D: {
        D3D11_TEXTURE1D_DESC d = {0};
        ID3D11Texture1D *texture = NULL;
        d.Width = r->Width; d.MipLevels = r->MipLevels; d.ArraySize = r->ArraySize;
        d.Format = r->Format; d.Usage = usage; d.BindFlags = bind;
        d.CPUAccessFlags = cpu; d.MiscFlags = misc;
        hr = ID3D11Device1_CreateTexture1D(pD->pDev1, &d, initial, &texture);
        r->pResource = (ID3D11Resource *)texture;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURE2D:
    case D3D10DDIRESOURCE_TEXTURECUBE: {
        D3D11_TEXTURE2D_DESC d = {0};
        ID3D11Texture2D *texture = NULL;
        d.Width = r->Width; d.Height = r->Height; d.MipLevels = r->MipLevels;
        d.ArraySize = r->ArraySize;
        if (pArgs->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE) {
            d.ArraySize = d.ArraySize ? d.ArraySize : 6;
            misc |= D3D11_RESOURCE_MISC_TEXTURECUBE;
        }
        d.Format = r->Format; d.SampleDesc = r->SampleDesc; d.Usage = usage;
        d.BindFlags = bind; d.CPUAccessFlags = cpu; d.MiscFlags = misc;
        hr = ID3D11Device1_CreateTexture2D(pD->pDev1, &d, initial, &texture);
        r->pResource = (ID3D11Resource *)texture;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURE3D: {
        D3D11_TEXTURE3D_DESC d = {0};
        ID3D11Texture3D *texture = NULL;
        d.Width = r->Width; d.Height = r->Height; d.Depth = r->Depth;
        d.MipLevels = r->MipLevels; d.Format = r->Format; d.Usage = usage;
        d.BindFlags = bind; d.CPUAccessFlags = cpu; d.MiscFlags = misc;
        hr = ID3D11Device1_CreateTexture3D(pD->pDev1, &d, initial, &texture);
        r->pResource = (ID3D11Resource *)texture;
        break;
    }
    default:
        break;
    }

    if (initial != NULL)
        HeapFree(GetProcessHeap(), 0, initial);
    if (FAILED(hr) || r->pResource == NULL) {
        r->pResource = NULL;
        tritonSetError(pD, FAILED(hr) ? hr : E_OUTOFMEMORY);
    }
}

void APIENTRY
tritonDestroyResource(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    /* ADOPTED scanout order is inverted on purpose: the runtime allocation
     * (the adopter) must be deallocated BEFORE the DXVK texture (the donor)
     * is released.  The KMD refuses to free donor pages while its adopter is
     * live, and destroying the donor first would sever the pairing and
     * permanently blank this primary.  Ordinary resources keep the original
     * texture-first order because a borrowed local import's DXVK texture
     * references the runtime allocation it wraps. */
    if (r != NULL && r->UsesAdoptedScanout && r->OwnsKmResource) {
        tritonDeallocateRuntimeResource(
            pD, r->hRTResource.handle, r->hKMAllocation);
        r->OwnsKmResource = FALSE;
        r->hKMResource = 0;
        r->hKMAllocation = 0;
    }
    if (r != NULL && r->pPresentStaging != NULL) {
        ID3D11Texture2D_Release(r->pPresentStaging);
        r->pPresentStaging = NULL;
    }
    if (r != NULL && r->pResource != NULL) {
        ID3D11Resource_Release(r->pResource);
        r->pResource = NULL;
    }
    if (r != NULL && r->OwnsKmResource) {
        tritonDeallocateRuntimeResource(
            pD, r->hRTResource.handle, r->hKMAllocation);
        r->OwnsKmResource = FALSE;
        r->hKMResource = 0;
        r->hKMAllocation = 0;
    }
}

void APIENTRY
tritonOpenResource(D3D10DDI_HDEVICE hDevice,
                   const D3D10DDIARG_OPENRESOURCE *pArgs,
                   D3D10DDI_HRESOURCE hResource,
                   D3D10DDI_HRTRESOURCE hRTResource)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    const D3DDDI_OPENALLOCATIONINFO2 *open_info;
    const struct agxw_alloc_private *private_data;
    D3D11_TEXTURE2D_DESC desc;
    TRITON_SHARED_TEXTURE_METADATA metadata;
    HANDLE shared_handle = NULL;
    uint32_t width, height, d3d_format;
    DXGI_FORMAT format;
    HRESULT hr;

    if (pD == NULL || r == NULL || pArgs == NULL || pD->pDev1 == NULL ||
        pArgs->NumAllocations != 1u || pArgs->pOpenAllocationInfo2 == NULL ||
        pArgs->hKMResource.handle == 0u) {
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    memset(r, 0, sizeof(*r));
    open_info = &pArgs->pOpenAllocationInfo2[0];
    private_data =
        (const struct agxw_alloc_private *)open_info->pPrivateDriverData;
    if (open_info->hAllocation == 0u ||
        agxw_alloc_private_validate(
            private_data, open_info->PrivateDriverDataSize) != 0 ||
        (private_data->flags & AGXW_ALLOC_SHAREABLE) == 0u ||
        agxw_standard_desc_unpack(private_data->reserved, &width, &height,
                                  &d3d_format) != 0) {
        tritonSetError(pD, DXGI_ERROR_UNSUPPORTED);
        return;
    }
    format = tritonD3dToDxgiFormat(d3d_format);
    if (format == DXGI_FORMAT_UNKNOWN) {
        tritonSetError(pD, DXGI_ERROR_UNSUPPORTED);
        return;
    }

    memset(&desc, 0, sizeof(desc));
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1u;
    desc.ArraySize = 1u;
    desc.Format = format;
    desc.SampleDesc.Count = 1u;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED |
                     D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    /*
     * Alias the producer's pixels through a REAL dxgkrnl share.
     *
     * The process-local allocation route was measured dead on hardware:
     * `hAllocation` is scoped to the D3DKMT device the runtime opened it
     * into, and Honeykrisp owns a different device, so its MakeResident /
     * UpdateGpuVirtualAddress calls are refused by dxgkrnl with
     * STATUS_INVALID_PARAMETER before the KMD is consulted (45/45 imports,
     * hr=0x80070057 at this log line). The one cross-device aliasing
     * dxgkrnl does permit is opening a shared kernel RESOURCE into a second
     * device, and this DDI receives exactly that resource in hKMResource:
     * D3DKMTShareObjects mints an NT handle from it and Honeykrisp opens
     * that handle into its own device. The 32-byte agxw_alloc_private
     * validated above still supplies the exact geometry, so DXVK's
     * Wine-only \\.\SharedGpuResource metadata device is never involved.
     *
     * Order: NT share first (correct by construction), then the local
     * tagged import (kept as a zero-cost A/B: if dxgkrnl semantics were
     * ever misjudged it would start succeeding and the log would say so),
     * then the legacy OpenSharedResource1 path strictly last.
     */
    tritonBuildSharedMetadata(&desc, &metadata);
    hr = tritonOpenNtShareTexture(pD, &desc, pArgs->hKMResource.handle,
                                  &r->pResource);
    TR_LOG("external: open via NT share resource=%u hr=0x%08lx",
           (unsigned)pArgs->hKMResource.handle, (unsigned long)hr);
    if (FAILED(hr) || r->pResource == NULL) {
        r->pResource = NULL;
        hr = tritonOpenLocalAllocationTexture(pD, &desc,
                                              open_info->hAllocation,
                                              &r->pResource);
        TR_LOG("external: open via local allocation=%u hr=0x%08lx",
               (unsigned)open_info->hAllocation, (unsigned long)hr);
    }
    if (FAILED(hr) || r->pResource == NULL) {
        r->pResource = NULL;
        if (!tritonShareKmObject(pArgs->hKMResource.handle, &shared_handle)) {
            tritonSetError(pD, HRESULT_FROM_WIN32(GetLastError()));
            return;
        }
        hr = tritonOpenAliasedTexture(pD, shared_handle, &metadata,
                                      &r->pResource);
        CloseHandle(shared_handle);
    }
    if (FAILED(hr) || r->pResource == NULL) {
        r->pResource = NULL;
        tritonSetError(pD, FAILED(hr) ? hr : E_FAIL);
        return;
    }

    r->hRTResource = hRTResource;
    r->Format = format;
    r->Width = width;
    r->Height = height;
    r->Depth = 1u;
    r->MipLevels = 1u;
    r->ArraySize = 1u;
    r->BindFlags = D3D10_DDI_BIND_RENDER_TARGET |
                   D3D10_DDI_BIND_SHADER_RESOURCE |
                   D3D10_DDI_BIND_PRESENT;
    r->SampleDesc.Count = 1u;
    r->Usage = D3D10_DDI_USAGE_DEFAULT;
    r->IsPresentable = TRUE;
    r->IsShared = TRUE;
    r->OwnsKmResource = FALSE;
    r->hKMResource = pArgs->hKMResource.handle;
    r->hKMAllocation = open_info->hAllocation;
    TR_LOG("OpenResource: aliased resource=%u allocation=%u %ux%u fmt=%u",
           (unsigned)r->hKMResource, (unsigned)r->hKMAllocation,
           (unsigned)width,
           (unsigned)height, (unsigned)format);
}

void APIENTRY
tritonResourceMap(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                  UINT subresource, D3D10_DDI_MAP map, UINT flags,
                  D3D10DDI_MAPPED_SUBRESOURCE *mapped)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    D3D11_MAPPED_SUBRESOURCE m = {0};
    HRESULT hr;
    UINT mapFlags = (flags & D3D10_DDI_MAP_FLAG_DONOTWAIT) ?
                    D3D11_MAP_FLAG_DO_NOT_WAIT : 0;
    if (mapped != NULL)
        memset(mapped, 0, sizeof(*mapped));
    if (pD == NULL || r == NULL || r->pResource == NULL || mapped == NULL)
        return;
    hr = ID3D11DeviceContext1_Map(pD->pCtx1, r->pResource, subresource,
                                  (D3D11_MAP)map, mapFlags, &m);
    if (FAILED(hr)) {
        tritonSetError(pD, hr == DXGI_ERROR_WAS_STILL_DRAWING ?
                       DXGI_DDI_ERR_WASSTILLDRAWING : hr);
        return;
    }
    mapped->pData = m.pData;
    mapped->RowPitch = m.RowPitch;
    mapped->DepthPitch = m.DepthPitch;
}

void APIENTRY
tritonResourceUnmap(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                    UINT subresource)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    if (pD != NULL && r != NULL && r->pResource != NULL)
        ID3D11DeviceContext1_Unmap(pD->pCtx1, r->pResource, subresource);
}

BOOL APIENTRY
tritonResourceIsStagingBusy(D3D10DDI_HDEVICE hDevice,
                            D3D10DDI_HRESOURCE hResource)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    D3D11_MAPPED_SUBRESOURCE mapped = {0};
    D3D11_MAP map;
    HRESULT hr;
    if (pD == NULL || r == NULL || r->pResource == NULL)
        return TRUE;
    if (r->MapFlags & D3D10_DDI_CPU_ACCESS_READ)
        map = D3D11_MAP_READ;
    else if (r->MapFlags & D3D10_DDI_CPU_ACCESS_WRITE)
        map = D3D11_MAP_WRITE;
    else
        return TRUE;
    hr = ID3D11DeviceContext1_Map(pD->pCtx1, r->pResource, 0, map,
                                  D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (SUCCEEDED(hr)) {
        ID3D11DeviceContext1_Unmap(pD->pCtx1, r->pResource, 0);
        return FALSE;
    }
    return TRUE;
}

void APIENTRY
tritonResourceUpdateSubresourceUP(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hResource, UINT subresource, const D3D10_DDI_BOX *box,
    const VOID *source, UINT rowPitch, UINT depthPitch)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    if (pD != NULL && r != NULL && r->pResource != NULL)
        ID3D11DeviceContext1_UpdateSubresource(pD->pCtx1, r->pResource,
            subresource, (const D3D11_BOX *)box, source, rowPitch, depthPitch);
}

void APIENTRY
tritonResourceUpdateSubresourceUP_11_1(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hResource, UINT subresource, const D3D10_DDI_BOX *box,
    const VOID *source, UINT rowPitch, UINT depthPitch, UINT flags)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    if (pD != NULL && r != NULL && r->pResource != NULL)
        ID3D11DeviceContext1_UpdateSubresource1(pD->pCtx1, r->pResource,
            subresource, (const D3D11_BOX *)box, source, rowPitch, depthPitch,
            flags);
}

void APIENTRY
tritonResourceCopy(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDst,
                   D3D10DDI_HRESOURCE hSrc)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)hDst.pDrvPrivate;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)hSrc.pDrvPrivate;
    if (pD != NULL && dst != NULL && src != NULL &&
        dst->pResource != NULL && src->pResource != NULL)
        ID3D11DeviceContext1_CopyResource(pD->pCtx1, dst->pResource, src->pResource);
}

void APIENTRY
tritonResourceCopyRegion(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hDst, UINT dstSubresource, UINT x, UINT y, UINT z,
    D3D10DDI_HRESOURCE hSrc, UINT srcSubresource, const D3D10_DDI_BOX *box)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)hDst.pDrvPrivate;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)hSrc.pDrvPrivate;
    if (pD != NULL && dst != NULL && src != NULL &&
        dst->pResource != NULL && src->pResource != NULL)
        ID3D11DeviceContext1_CopySubresourceRegion(pD->pCtx1, dst->pResource,
            dstSubresource, x, y, z, src->pResource, srcSubresource,
            (const D3D11_BOX *)box);
}

void APIENTRY
tritonResourceCopyRegion_11_1(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hDst, UINT dstSubresource, UINT x, UINT y, UINT z,
    D3D10DDI_HRESOURCE hSrc, UINT srcSubresource, const D3D10_DDI_BOX *box,
    UINT flags)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)hDst.pDrvPrivate;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)hSrc.pDrvPrivate;
    if (pD != NULL && dst != NULL && src != NULL &&
        dst->pResource != NULL && src->pResource != NULL)
        ID3D11DeviceContext1_CopySubresourceRegion1(pD->pCtx1, dst->pResource,
            dstSubresource, x, y, z, src->pResource, srcSubresource,
            (const D3D11_BOX *)box, flags);
}

void APIENTRY
tritonResourceResolveSubresource(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hDst, UINT dstSubresource, D3D10DDI_HRESOURCE hSrc,
    UINT srcSubresource, DXGI_FORMAT format)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)hDst.pDrvPrivate;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)hSrc.pDrvPrivate;
    if (pD != NULL && dst != NULL && src != NULL &&
        dst->pResource != NULL && src->pResource != NULL)
        ID3D11DeviceContext1_ResolveSubresource(pD->pCtx1, dst->pResource,
            dstSubresource, src->pResource, srcSubresource, format);
}

void APIENTRY
tritonResourceReadAfterWriteHazard(D3D10DDI_HDEVICE hDevice,
                                  D3D10DDI_HRESOURCE hResource)
{
    (void)hDevice; (void)hResource;
}

void APIENTRY
tritonShaderResourceViewReadAfterWriteHazard(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HSHADERRESOURCEVIEW hView, D3D10DDI_HRESOURCE hResource)
{
    (void)hDevice; (void)hView; (void)hResource;
}

static BOOL
tritonFillConstantBuffers(UINT start, UINT count,
                          const D3D10DDI_HRESOURCE *handles,
                          ID3D11Buffer **out)
{
    if (start > D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT ||
        count > D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - start)
        return FALSE;
    for (UINT i = 0; i < count; ++i) {
        PTRITON_RESOURCE r = handles ? (PTRITON_RESOURCE)handles[i].pDrvPrivate : NULL;
        out[i] = r ? (ID3D11Buffer *)r->pResource : NULL;
    }
    return TRUE;
}

#define TRITON_CB10(stage, method) \
void APIENTRY tritonCs_ ## stage ## _Set10(D3D10DDI_HDEVICE hDevice, UINT start, \
    UINT count, const D3D10DDI_HRESOURCE *handles) \
{ \
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate; \
    ID3D11Buffer *buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {0}; \
    if (pD == NULL || !tritonFillConstantBuffers(start, count, handles, buffers)) { \
        tritonSetError(pD, E_INVALIDARG); return; \
    } \
    ID3D11DeviceContext1_ ## method(pD->pCtx1, start, count, buffers); \
}

TRITON_CB10(VS, VSSetConstantBuffers)
TRITON_CB10(PS, PSSetConstantBuffers)
TRITON_CB10(GS, GSSetConstantBuffers)
TRITON_CB10(HS, HSSetConstantBuffers)
TRITON_CB10(DS, DSSetConstantBuffers)
TRITON_CB10(CS, CSSetConstantBuffers)
#undef TRITON_CB10

#define TRITON_CB11(stage, method) \
void APIENTRY tritonCs_ ## stage ## _Set11_1(D3D10DDI_HDEVICE hDevice, UINT start, \
    UINT count, const D3D10DDI_HRESOURCE *handles, const UINT *first, \
    const UINT *numbers) \
{ \
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate; \
    ID3D11Buffer *buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {0}; \
    if (pD == NULL || !tritonFillConstantBuffers(start, count, handles, buffers)) { \
        tritonSetError(pD, E_INVALIDARG); return; \
    } \
    ID3D11DeviceContext1_ ## method(pD->pCtx1, start, count, buffers, first, numbers); \
}

TRITON_CB11(VS, VSSetConstantBuffers1)
TRITON_CB11(PS, PSSetConstantBuffers1)
TRITON_CB11(GS, GSSetConstantBuffers1)
TRITON_CB11(HS, HSSetConstantBuffers1)
TRITON_CB11(DS, DSSetConstantBuffers1)
TRITON_CB11(CS, CSSetConstantBuffers1)
#undef TRITON_CB11

void APIENTRY
tritonDefaultCbUpdateSubresourceUP(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hResource, UINT subresource, const D3D10_DDI_BOX *box,
    const VOID *source, UINT rowPitch, UINT depthPitch)
{
    tritonResourceUpdateSubresourceUP(hDevice, hResource, subresource, box,
                                      source, rowPitch, depthPitch);
}

void APIENTRY
tritonDefaultCbUpdateSubresourceUP_11_1(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hResource, UINT subresource, const D3D10_DDI_BOX *box,
    const VOID *source, UINT rowPitch, UINT depthPitch, UINT flags)
{
    tritonResourceUpdateSubresourceUP_11_1(hDevice, hResource, subresource, box,
                                           source, rowPitch, depthPitch, flags);
}

void APIENTRY
tritonUpdateTileMappings(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hTiled,
    UINT regions, const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *coords,
    const D3DWDDM1_3DDI_TILE_REGION_SIZE *sizes, D3D10DDI_HRESOURCE hPool,
    UINT ranges, const UINT *rangeFlags, const UINT *starts,
    const UINT *counts, UINT flags)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE tiled = (PTRITON_RESOURCE)hTiled.pDrvPrivate;
    PTRITON_RESOURCE pool = (PTRITON_RESOURCE)hPool.pDrvPrivate;
    HRESULT hr;
    if (pD == NULL || pD->pCtx2 == NULL || tiled == NULL || tiled->pResource == NULL)
        return;
    hr = ID3D11DeviceContext2_UpdateTileMappings(pD->pCtx2, tiled->pResource,
        regions, (const D3D11_TILED_RESOURCE_COORDINATE *)coords,
        (const D3D11_TILE_REGION_SIZE *)sizes,
        pool ? (ID3D11Buffer *)pool->pResource : NULL, ranges, rangeFlags,
        starts, counts, flags);
    if (FAILED(hr)) tritonSetError(pD, hr);
}

void APIENTRY
tritonCopyTileMappings(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDst,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *dstCoord,
    D3D10DDI_HRESOURCE hSrc,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *srcCoord,
    const D3DWDDM1_3DDI_TILE_REGION_SIZE *size, UINT flags)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)hDst.pDrvPrivate;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)hSrc.pDrvPrivate;
    HRESULT hr;
    if (pD == NULL || pD->pCtx2 == NULL || dst == NULL || src == NULL ||
        dst->pResource == NULL || src->pResource == NULL) return;
    hr = ID3D11DeviceContext2_CopyTileMappings(pD->pCtx2, dst->pResource,
        (const D3D11_TILED_RESOURCE_COORDINATE *)dstCoord, src->pResource,
        (const D3D11_TILED_RESOURCE_COORDINATE *)srcCoord,
        (const D3D11_TILE_REGION_SIZE *)size, flags);
    if (FAILED(hr)) tritonSetError(pD, hr);
}

void APIENTRY
tritonCopyTiles(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hTiled,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *coord,
    const D3DWDDM1_3DDI_TILE_REGION_SIZE *size, D3D10DDI_HRESOURCE hBuffer,
    UINT64 offset, UINT flags)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE tiled = (PTRITON_RESOURCE)hTiled.pDrvPrivate;
    PTRITON_RESOURCE buffer = (PTRITON_RESOURCE)hBuffer.pDrvPrivate;
    if (pD != NULL && pD->pCtx2 != NULL && tiled != NULL && buffer != NULL &&
        tiled->pResource != NULL && buffer->pResource != NULL)
        ID3D11DeviceContext2_CopyTiles(pD->pCtx2, tiled->pResource,
            (const D3D11_TILED_RESOURCE_COORDINATE *)coord,
            (const D3D11_TILE_REGION_SIZE *)size,
            (ID3D11Buffer *)buffer->pResource, offset, flags);
}

void APIENTRY
tritonUpdateTiles(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hTiled,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *coord,
    const D3DWDDM1_3DDI_TILE_REGION_SIZE *size, const VOID *source, UINT flags)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE tiled = (PTRITON_RESOURCE)hTiled.pDrvPrivate;
    if (pD != NULL && pD->pCtx2 != NULL && tiled != NULL && tiled->pResource != NULL)
        ID3D11DeviceContext2_UpdateTiles(pD->pCtx2, tiled->pResource,
            (const D3D11_TILED_RESOURCE_COORDINATE *)coord,
            (const D3D11_TILE_REGION_SIZE *)size, source, flags);
}

static ID3D11DeviceChild *
tritonHandleToChild(D3D11DDI_HANDLETYPE type, VOID *handle)
{
    if (handle == NULL) return NULL;
    switch (type) {
    case D3D10DDI_HT_RESOURCE:
        return (ID3D11DeviceChild *)((PTRITON_RESOURCE)handle)->pResource;
    case D3D10DDI_HT_SHADERRESOURCEVIEW:
        return (ID3D11DeviceChild *)((PTRITON_SRVIEW)handle)->pSRV;
    case D3D10DDI_HT_RENDERTARGETVIEW:
        return (ID3D11DeviceChild *)((PTRITON_RTVIEW)handle)->pRTV;
    case D3D10DDI_HT_DEPTHSTENCILVIEW:
        return (ID3D11DeviceChild *)((PTRITON_DSVIEW)handle)->pDSV;
    case D3D11DDI_HT_UNORDEREDACCESSVIEW:
        return (ID3D11DeviceChild *)((PTRITON_UAVIEW)handle)->pUAV;
    default:
        return NULL;
    }
}

void APIENTRY
tritonTiledResourceBarrier(D3D10DDI_HDEVICE hDevice,
    D3D11DDI_HANDLETYPE beforeType, VOID *before,
    D3D11DDI_HANDLETYPE afterType, VOID *after)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    if (pD != NULL && pD->pCtx2 != NULL)
        ID3D11DeviceContext2_TiledResourceBarrier(pD->pCtx2,
            tritonHandleToChild(beforeType, before),
            tritonHandleToChild(afterType, after));
}

void APIENTRY
tritonGetMipPacking(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                    UINT *packed, UINT *tiles)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    D3D11_PACKED_MIP_DESC desc = {0};
    UINT count = 0;
    if (packed) *packed = 0;
    if (tiles) *tiles = 0;
    if (pD == NULL || pD->pDev2 == NULL || r == NULL || r->pResource == NULL)
        return;
    ID3D11Device2_GetResourceTiling(pD->pDev2, r->pResource, NULL, &desc,
                                    NULL, &count, 0, NULL);
    if (packed) *packed = desc.NumPackedMips;
    if (tiles) *tiles = desc.NumTilesForPackedMips;
}

void APIENTRY
tritonResizeTilePool(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                     UINT64 size)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    HRESULT hr;
    if (pD == NULL || pD->pCtx2 == NULL || r == NULL || r->pResource == NULL)
        return;
    hr = ID3D11DeviceContext2_ResizeTilePool(pD->pCtx2,
                                             (ID3D11Buffer *)r->pResource, size);
    if (FAILED(hr)) tritonSetError(pD, hr);
}

void APIENTRY
tritonGetResourceLayout(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
    UINT count, D3DKMT_HANDLE *allocation, D3DWDDM2_0DDI_TEXTURE_LAYOUT *layout,
    UINT *transition, D3DWDDM2_0DDI_SUBRESOURCE_LAYOUT *subresources)
{
    (void)hDevice; (void)hResource;
    if (allocation) *allocation = 0;
    if (layout) *layout = D3DWDDM2_0DDI_TL_UNDEFINED;
    if (transition) *transition = 0;
    if (subresources) memset(subresources, 0, count * sizeof(*subresources));
}

void APIENTRY tritonSetHardwareProtection(D3D10DDI_HDEVICE d, D3D10DDI_HRESOURCE r, BOOL f)
{ (void)d; (void)r; (void)f; }
void APIENTRY tritonSetHardwareProtectionState(D3D10DDI_HDEVICE d, BOOL f)
{ (void)d; (void)f; }
void APIENTRY tritonAcquireResource(D3D10DDI_HDEVICE d, D3D10DDI_HRESOURCE r, HANDLE h)
{ (void)d; (void)r; (void)h; }
void APIENTRY tritonReleaseResource(D3D10DDI_HDEVICE d, D3D10DDI_HRESOURCE r, HANDLE h)
{ (void)d; (void)r; (void)h; }
