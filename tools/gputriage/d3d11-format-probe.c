#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <stdio.h>

static void probe(ID3D11Device *device, DXGI_FORMAT format, const char *name)
{
    UINT support = 0;
    HRESULT hr = ID3D11Device_CheckFormatSupport(device, format, &support);
    printf("FORMAT name=%s value=%u hr=0x%08lx support=0x%08x"
           " texture2d=%u shader_sample=%u render_target=%u blendable=%u"
           " display=%u\n",
           name, (unsigned)format, (unsigned long)hr, support,
           !!(support & D3D11_FORMAT_SUPPORT_TEXTURE2D),
           !!(support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE),
           !!(support & D3D11_FORMAT_SUPPORT_RENDER_TARGET),
           !!(support & D3D11_FORMAT_SUPPORT_BLENDABLE),
           !!(support & D3D11_FORMAT_SUPPORT_DISPLAY));
}

int main(void)
{
    IDXGIFactory2 *factory = NULL;
    IDXGIAdapter1 *adapter = NULL;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    D3D_FEATURE_LEVEL requested = D3D_FEATURE_LEVEL_11_0;
    D3D_FEATURE_LEVEL obtained = 0;
    HRESULT hr = CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&factory);
    if (FAILED(hr)) {
        printf("FAIL CreateDXGIFactory1 hr=0x%08lx\n", (unsigned long)hr);
        return 2;
    }
    hr = IDXGIFactory2_EnumAdapters1(factory, 0, &adapter);
    if (FAILED(hr)) {
        printf("FAIL EnumAdapters1 hr=0x%08lx\n", (unsigned long)hr);
        return 3;
    }
    hr = D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN,
                           NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                           &requested, 1, D3D11_SDK_VERSION,
                           &device, &obtained, &context);
    printf("DEVICE hr=0x%08lx feature=0x%x\n", (unsigned long)hr,
           (unsigned)obtained);
    if (FAILED(hr))
        return 4;

    probe(device, DXGI_FORMAT_B8G8R8A8_UNORM, "BGRA8");
    probe(device, DXGI_FORMAT_B8G8R8X8_UNORM, "BGRX8");
    probe(device, DXGI_FORMAT_R8G8B8A8_UNORM, "RGBA8");

    ID3D11DeviceContext_Release(context);
    ID3D11Device_Release(device);
    IDXGIAdapter1_Release(adapter);
    IDXGIFactory2_Release(factory);
    return 0;
}
