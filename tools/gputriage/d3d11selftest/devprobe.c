#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <stdio.h>
int main(void)
{
    DWORD sess = 0xffffffff;
    ProcessIdToSessionId(GetCurrentProcessId(), &sess);
    HWINSTA ws = GetProcessWindowStation();
    char wsname[128] = {0};
    DWORD wsn = 0;
    if (ws) GetUserObjectInformationA(ws, UOI_NAME, wsname, sizeof(wsname), &wsn);
    printf("pid=%lu session=%lu winsta=%s\n",
           (unsigned long)GetCurrentProcessId(), (unsigned long)sess, wsname);
    /* Which binaries are we actually talking to? A wrong d3d11/dxgi/ICD is
     * indistinguishable from a driver bug from the app side. */
    const char *mods[] = {"d3d11.dll", "dxgi.dll", "vulkan-1.dll",
                          "AuroraD3D11Triton.dll", "dxvk_d3d11.dll"};
    for (int i = 0; i < 5; i++) {
        HMODULE h = GetModuleHandleA(mods[i]);
        if (!h) { h = LoadLibraryA(mods[i]); }
        char path[512] = {0};
        if (h) GetModuleFileNameA(h, path, sizeof(path));
        printf("mod %-24s %s\n", mods[i], h ? path : "(not loaded)");
    }
    IDXGIFactory2 *f = NULL; IDXGIAdapter1 *a0 = NULL;
    CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&f);
    IDXGIFactory2_EnumAdapters1(f, 0, &a0);
    if (a0) {
        DXGI_ADAPTER_DESC1 ad;
        IDXGIAdapter1_GetDesc1(a0, &ad);
        /* An adapter that reports zero of every memory pool is a shape the
         * runtime can legitimately refuse; distinguish that from a driver
         * fault before blaming device creation. */
        printf("adapter0 dedvid=%lluMiB dedsys=%lluMiB sharedsys=%lluMiB flags=0x%x\n",
               (unsigned long long)(ad.DedicatedVideoMemory >> 20),
               (unsigned long long)(ad.DedicatedSystemMemory >> 20),
               (unsigned long long)(ad.SharedSystemMemory >> 20),
               (unsigned)ad.Flags);
    }
    struct { const char *n; D3D_FEATURE_LEVEL fl; UINT flags; } t[] = {
        {"11_1 flags=0",        D3D_FEATURE_LEVEL_11_1, 0},
        {"11_0 flags=0",        D3D_FEATURE_LEVEL_11_0, 0},
        {"10_1 flags=0",        D3D_FEATURE_LEVEL_10_1, 0},
        {"10_0 flags=0",        D3D_FEATURE_LEVEL_10_0, 0},
        {"11_0 BGRA",           D3D_FEATURE_LEVEL_11_0, D3D11_CREATE_DEVICE_BGRA_SUPPORT},
        {"11_0 SINGLETHREADED", D3D_FEATURE_LEVEL_11_0, D3D11_CREATE_DEVICE_SINGLETHREADED},
    };
    for (int i = 0; i < 6; i++) {
        ID3D11Device *d = NULL; ID3D11DeviceContext *c = NULL;
        D3D_FEATURE_LEVEL got = 0;
        HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)a0, D3D_DRIVER_TYPE_UNKNOWN,
                                       NULL, t[i].flags, &t[i].fl, 1,
                                       D3D11_SDK_VERSION, &d, &got, &c);
        printf("%-22s hr=0x%08lx got=0x%x\n", t[i].n, (unsigned long)hr, (unsigned)got);
        if (d) ID3D11Device_Release(d);
        if (c) ID3D11DeviceContext_Release(c);
    }
    ID3D11Device *d = NULL; D3D_FEATURE_LEVEL got = 0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0,
                                   D3D11_SDK_VERSION, &d, &got, NULL);
    printf("%-22s hr=0x%08lx got=0x%x\n", "WARP", (unsigned long)hr, (unsigned)got);
    return 0;
}
