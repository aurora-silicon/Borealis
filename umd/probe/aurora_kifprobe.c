/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * aurora-kifprobe.exe: minimal D3D11 device-creation harness for the KIF
 * probe (compat/tritonKif.c).
 *
 * Usage on the guest, over ssh:
 *
 *   echo aurora-kifprobe.exe > C:\ProgramData\AuroraSilicon\kif-probe-early.on
 *   .\aurora-kifprobe.exe
 *   type C:\ProgramData\AuroraSilicon\kif-probe.log
 *
 * Creating the D3D11 device loads the registered UMD; tritonCreateDevice sees
 * the gate naming this image and runs the EARLY probe -- the full sequence
 * including pinned GPU-VA reservation, which only means anything before the
 * in-process Honeykrisp stack reserves the VA space.
 *
 * d3d11.dll is loaded dynamically so this binary statically imports only
 * kernel32 and runs even where the D3D runtime is absent (it then reports
 * SKIP, mirroring the Stage B convention of aurora-ddiprobe.exe).
 */

#include <windows.h>

#include <stdio.h>

typedef HRESULT(WINAPI *PFN_D3D11CREATEDEVICE)(
    void *pAdapter, int DriverType, HMODULE Software, UINT Flags,
    const UINT *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
    void **ppDevice, UINT *pFeatureLevel, void **ppImmediateContext);

#define KIFPROBE_D3D_DRIVER_TYPE_HARDWARE 1
#define KIFPROBE_D3D11_SDK_VERSION 7

int
main(void)
{
    HMODULE d3d11 = LoadLibraryExA("d3d11.dll", NULL,
                                   LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (d3d11 == NULL) {
        printf("KIFPROBE SKIP: d3d11.dll not loadable (gle=%lu)\n",
               GetLastError());
        return 2;
    }

    PFN_D3D11CREATEDEVICE create =
        (PFN_D3D11CREATEDEVICE)(void *)GetProcAddress(d3d11,
                                                      "D3D11CreateDevice");
    if (create == NULL) {
        printf("KIFPROBE SKIP: D3D11CreateDevice not exported\n");
        return 2;
    }

    /* Feature levels 11.0 down to 10.0, the range the Triton UMD accepts. */
    const UINT levels[] = {0xb000, 0xa100, 0xa000};
    void *device = NULL;
    void *context = NULL;
    UINT got = 0;

    HRESULT hr = create(NULL, KIFPROBE_D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                        levels, (UINT)(sizeof(levels) / sizeof(levels[0])),
                        KIFPROBE_D3D11_SDK_VERSION, &device, &got, &context);
    printf("KIFPROBE D3D11CreateDevice hr=0x%08lx featureLevel=0x%04x\n",
           (unsigned long)hr, got);
    printf("KIFPROBE results: type C:\\ProgramData\\AuroraSilicon\\"
           "kif-probe.log\n");

    /* Release through the vtables without linking any COM helper. */
    if (context != NULL) {
        ULONG(WINAPI * release)(void *) =
            (ULONG(WINAPI *)(void *))(*(void ***)context)[2];
        release(context);
    }
    if (device != NULL) {
        ULONG(WINAPI * release)(void *) =
            (ULONG(WINAPI *)(void *))(*(void ***)device)[2];
        release(device);
    }
    FreeLibrary(d3d11);
    return SUCCEEDED(hr) ? 0 : 1;
}
