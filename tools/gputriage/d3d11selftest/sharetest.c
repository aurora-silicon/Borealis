/*
 * Does D3D11 RESOURCE SHARING work on this adapter?
 *
 * The compositor's black desktop traces to a primary that comes back with
 * hKMResource=0, after which agx_d3dkmt_bo_export_external refuses
 * (record.resource=0x0, want_external_type=2) and no BO is ever tagged
 * SCANOUT_DONOR (ADOPT latch=0).  A KM resource is only created for a SHARED
 * resource, so this probe exercises sharing directly and in isolation:
 *
 *   1 legacy shared       (MISC_SHARED)                -> GetSharedHandle
 *   2 NT-handle shared    (MISC_SHARED_NTHANDLE)       -> CreateSharedHandle
 *   3 keyed mutex + NT    (adds MISC_SHARED_KEYEDMUTEX)
 *   4 reopen              OpenSharedResource1 on the NT handle
 *
 * Each step prints its own HRESULT so a partial capability is visible rather
 * than collapsing to one pass/fail.
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <stdio.h>

static const char *hrn(HRESULT hr)
{
    switch ((unsigned long)hr) {
    case 0x00000000ul: return "S_OK";
    case 0x80070057ul: return "E_INVALIDARG";
    case 0x80004001ul: return "E_NOTIMPL";
    case 0x80004005ul: return "E_FAIL";
    case 0x8007000eul: return "E_OUTOFMEMORY";
    case 0x887a0001ul: return "DXGI_ERROR_INVALID_CALL";
    case 0x887a0004ul: return "DXGI_ERROR_UNSUPPORTED";
    case 0x887a0005ul: return "DXGI_ERROR_DEVICE_REMOVED";
    case 0x887a0022ul: return "DXGI_ERROR_NAME_ALREADY_EXISTS";
    default: return "?";
    }
}

static void try_share(ID3D11Device *dev, const char *label, UINT misc, int nt)
{
    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = 256; td.Height = 256; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = misc;

    ID3D11Texture2D *tex = NULL;
    HRESULT hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &tex);
    printf("%-22s CreateTexture2D(misc=0x%02x) hr=0x%08lx %s\n",
           label, misc, (unsigned long)hr, hrn(hr));
    if (FAILED(hr)) return;

    IDXGIResource1 *res1 = NULL;
    hr = ID3D11Texture2D_QueryInterface(tex, &IID_IDXGIResource1, (void **)&res1);
    printf("%-22s QI IDXGIResource1      hr=0x%08lx %s\n", label, (unsigned long)hr, hrn(hr));

    if (nt && SUCCEEDED(hr)) {
        HANDLE h = NULL;
        hr = IDXGIResource1_CreateSharedHandle(res1, NULL, DXGI_SHARED_RESOURCE_READ |
                                               DXGI_SHARED_RESOURCE_WRITE, NULL, &h);
        printf("%-22s CreateSharedHandle     hr=0x%08lx %s handle=%p\n",
               label, (unsigned long)hr, hrn(hr), h);
        if (SUCCEEDED(hr) && h) {
            ID3D11Device1 *dev1 = NULL;
            if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_ID3D11Device1, (void **)&dev1))) {
                ID3D11Texture2D *opened = NULL;
                HRESULT ohr = ID3D11Device1_OpenSharedResource1(
                    dev1, h, &IID_ID3D11Texture2D, (void **)&opened);
                printf("%-22s OpenSharedResource1    hr=0x%08lx %s\n",
                       label, (unsigned long)ohr, hrn(ohr));
                if (opened) ID3D11Texture2D_Release(opened);
                ID3D11Device1_Release(dev1);
            }
            CloseHandle(h);
        }
    } else if (!nt) {
        IDXGIResource *res = NULL;
        if (SUCCEEDED(ID3D11Texture2D_QueryInterface(tex, &IID_IDXGIResource, (void **)&res))) {
            HANDLE h = NULL;
            hr = IDXGIResource_GetSharedHandle(res, &h);
            printf("%-22s GetSharedHandle        hr=0x%08lx %s handle=%p\n",
                   label, (unsigned long)hr, hrn(hr), h);
            IDXGIResource_Release(res);
        }
    }
    if (res1) IDXGIResource1_Release(res1);
    ID3D11Texture2D_Release(tex);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = 0;
    D3D_FEATURE_LEVEL want[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                                   want, 2, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    printf("D3D11CreateDevice hr=0x%08lx %s fl=0x%x\n",
           (unsigned long)hr, hrn(hr), (unsigned)fl);
    if (FAILED(hr)) return 1;
    printf("TRITON_KEEP_MISC_SHARED=%s\n",
           getenv("TRITON_KEEP_MISC_SHARED") ? getenv("TRITON_KEEP_MISC_SHARED") : "(unset)");

    try_share(dev, "plain(no share)", 0, 0);
    try_share(dev, "legacy MISC_SHARED", D3D11_RESOURCE_MISC_SHARED, 0);
    try_share(dev, "NTHANDLE", D3D11_RESOURCE_MISC_SHARED_NTHANDLE, 1);
    try_share(dev, "NTHANDLE+KEYEDMUTEX",
              D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX, 1);
    printf("done\n");
    return 0;
}
