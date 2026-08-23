/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * aurora-allocpair-probe.exe: disposable real-D3D11-runtime harness for the
 * Triton AllocateCb-pair diagnostic.
 *
 * This program creates a device and one deliberately recognizable texture.
 * It never creates a context workload, renders, submits, presents, or asks
 * for scanout.  Triton recognizes the exact process name, environment opt-in,
 * and texture shape, then substitutes the diagnostic callback transaction in
 * its CreateResource DDI.  CreateTexture2D success is the verdict.
 */

#define COBJMACROS
#include <windows.h>
#include <d3d11.h>

#include <stdio.h>

#define ALLOC_PAIR_PROBE_ENV "AURORA_ALLOC_PAIR_PROBE"
#define ALLOC_PAIR_PROBE_LOG_ENV "AURORA_TRITON_LOG"
#define ALLOC_PAIR_PROBE_LOG_PATH "C:\\aurora\\logs\\triton.log"
#define ALLOC_PAIR_PROBE_WIDTH 257u
#define ALLOC_PAIR_PROBE_HEIGHT 129u

typedef HRESULT(WINAPI *PFN_ALLOC_PAIR_D3D11_CREATE_DEVICE)(
    IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **,
    D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);

int
main(void)
{
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    D3D11_TEXTURE2D_DESC desc;
    HMODULE d3d11;
    PFN_ALLOC_PAIR_D3D11_CREATE_DEVICE create_device;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    ID3D11Texture2D *texture = NULL;
    D3D_FEATURE_LEVEL feature_level = 0;
    HRESULT device_hr;
    HRESULT texture_hr = E_FAIL;

    /* The diagnostic process may be terminated by the runtime while unwinding
     * a failed CreateTexture2D.  Pipe redirection otherwise makes stdio fully
     * buffered and loses the only user-mode HRESULT. */
    (void)setvbuf(stdout, NULL, _IONBF, 0);
    (void)setvbuf(stderr, NULL, _IONBF, 0);
    printf("ALLOC_PAIR_PROBE begin pid=%lu\n",
           (unsigned long)GetCurrentProcessId());

    if (!SetEnvironmentVariableA(ALLOC_PAIR_PROBE_ENV, "1") ||
        !SetEnvironmentVariableA(ALLOC_PAIR_PROBE_LOG_ENV,
                                 ALLOC_PAIR_PROBE_LOG_PATH)) {
        printf("ALLOC_PAIR_PROBE FAIL env gle=%lu\n",
               (unsigned long)GetLastError());
        return 1;
    }
    d3d11 = LoadLibraryExA("d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (d3d11 == NULL) {
        printf("ALLOC_PAIR_PROBE FAIL load_d3d11 gle=%lu\n",
               (unsigned long)GetLastError());
        return 1;
    }
    create_device = (PFN_ALLOC_PAIR_D3D11_CREATE_DEVICE)(void *)
        GetProcAddress(d3d11, "D3D11CreateDevice");
    if (create_device == NULL) {
        printf("ALLOC_PAIR_PROBE FAIL resolve_D3D11CreateDevice\n");
        FreeLibrary(d3d11);
        return 1;
    }

    printf("ALLOC_PAIR_PROBE create_device begin\n");
    device_hr = create_device(
        NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels, (UINT)(sizeof(levels) / sizeof(levels[0])),
        D3D11_SDK_VERSION, &device, &feature_level, &context);
    printf("ALLOC_PAIR_PROBE device_hr=0x%08lx feature_level=0x%04x\n",
           (unsigned long)device_hr, (unsigned)feature_level);
    if (SUCCEEDED(device_hr) && device != NULL) {
        ZeroMemory(&desc, sizeof(desc));
        desc.Width = ALLOC_PAIR_PROBE_WIDTH;
        desc.Height = ALLOC_PAIR_PROBE_HEIGHT;
        desc.MipLevels = 1u;
        desc.ArraySize = 1u;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1u;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        printf("ALLOC_PAIR_PROBE create_texture begin shape=%ux%u\n",
               ALLOC_PAIR_PROBE_WIDTH, ALLOC_PAIR_PROBE_HEIGHT);
        texture_hr = ID3D11Device_CreateTexture2D(
            device, &desc, NULL, &texture);
    }
    printf("ALLOC_PAIR_PROBE texture_hr=0x%08lx texture=%p shape=%ux%u\n",
           (unsigned long)texture_hr, (void *)texture,
           ALLOC_PAIR_PROBE_WIDTH, ALLOC_PAIR_PROBE_HEIGHT);

    printf("ALLOC_PAIR_PROBE release begin\n");
    if (texture != NULL)
        ID3D11Texture2D_Release(texture);
    if (context != NULL)
        ID3D11DeviceContext_Release(context);
    if (device != NULL)
        ID3D11Device_Release(device);
    FreeLibrary(d3d11);
    printf("ALLOC_PAIR_PROBE release end\n");

    if (SUCCEEDED(texture_hr) && texture != NULL) {
        printf("ALLOC_PAIR_PROBE PASS\n");
        return 0;
    }
    printf("ALLOC_PAIR_PROBE FAIL\n");
    return 1;
}
