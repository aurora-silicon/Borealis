#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <stdio.h>

static void probe(ID3D11Device *device, DXGI_FORMAT format, const char *name)
{
    UINT support = 0;
    UINT quality1 = 0;
    UINT quality2 = 0;
    UINT quality4 = 0;
    UINT quality8 = 0;
    HRESULT hr = ID3D11Device_CheckFormatSupport(device, format, &support);
    HRESULT hr1 = ID3D11Device_CheckMultisampleQualityLevels(
        device, format, 1, &quality1);
    HRESULT hr2 = ID3D11Device_CheckMultisampleQualityLevels(
        device, format, 2, &quality2);
    HRESULT hr4 = ID3D11Device_CheckMultisampleQualityLevels(
        device, format, 4, &quality4);
    HRESULT hr8 = ID3D11Device_CheckMultisampleQualityLevels(
        device, format, 8, &quality8);
    printf("FORMAT name=%s value=%u hr=0x%08lx support=0x%08x"
           " texture2d=%u shader_sample=%u render_target=%u blendable=%u"
           " display=%u msaa1_hr=0x%08lx msaa1=%u"
           " msaa2_hr=0x%08lx msaa2=%u"
           " msaa4_hr=0x%08lx msaa4=%u"
           " msaa8_hr=0x%08lx msaa8=%u\n",
           name, (unsigned)format, (unsigned long)hr, support,
           !!(support & D3D11_FORMAT_SUPPORT_TEXTURE2D),
           !!(support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE),
           !!(support & D3D11_FORMAT_SUPPORT_RENDER_TARGET),
           !!(support & D3D11_FORMAT_SUPPORT_BLENDABLE),
           !!(support & D3D11_FORMAT_SUPPORT_DISPLAY),
           (unsigned long)hr1, quality1,
           (unsigned long)hr2, quality2,
           (unsigned long)hr4, quality4,
           (unsigned long)hr8, quality8);
}

static void probe_rgba_family_views(ID3D11Device *device)
{
    D3D11_TEXTURE2D_DESC texture_desc = {0};
    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {0};
    D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {0};
    ID3D11Texture2D *texture = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    HRESULT texture_hr;
    HRESULT srv_hr = E_UNEXPECTED;
    HRESULT rtv_hr = E_UNEXPECTED;

    texture_desc.Width = 64;
    texture_desc.Height = 64;
    texture_desc.MipLevels = 1;
    texture_desc.ArraySize = 1;
    texture_desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    texture_desc.SampleDesc.Count = 1;
    texture_desc.Usage = D3D11_USAGE_DEFAULT;
    texture_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE |
                             D3D11_BIND_RENDER_TARGET;

    texture_hr = ID3D11Device_CreateTexture2D(
        device, &texture_desc, NULL, &texture);
    if (SUCCEEDED(texture_hr)) {
        srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Texture2D.MipLevels = 1;
        srv_hr = ID3D11Device_CreateShaderResourceView(
            device, (ID3D11Resource *)texture, &srv_desc, &srv);

        rtv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        rtv_hr = ID3D11Device_CreateRenderTargetView(
            device, (ID3D11Resource *)texture, &rtv_desc, &rtv);
    }

    printf("RGBA_FAMILY texture_hr=0x%08lx srv_hr=0x%08lx"
           " rtv_hr=0x%08lx\n",
           (unsigned long)texture_hr, (unsigned long)srv_hr,
           (unsigned long)rtv_hr);
    if (rtv)
        ID3D11RenderTargetView_Release(rtv);
    if (srv)
        ID3D11ShaderResourceView_Release(srv);
    if (texture)
        ID3D11Texture2D_Release(texture);
}

int main(void)
{
    IDXGIFactory2 *factory = NULL;
    IDXGIAdapter1 *adapter = NULL;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    const D3D_FEATURE_LEVEL requested[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D_FEATURE_LEVEL obtained = 0;
    setvbuf(stdout, NULL, _IONBF, 0);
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
                           requested, ARRAYSIZE(requested), D3D11_SDK_VERSION,
                           &device, &obtained, &context);
    printf("DEVICE hr=0x%08lx feature=0x%x\n", (unsigned long)hr,
           (unsigned)obtained);
    if (FAILED(hr))
        return 4;

    probe(device, DXGI_FORMAT_R8G8B8A8_TYPELESS, "RGBA8_TYPELESS");
    probe(device, DXGI_FORMAT_R8G8B8A8_UNORM, "RGBA8");
    probe(device, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "RGBA8_SRGB");
    probe(device, DXGI_FORMAT_B8G8R8A8_TYPELESS, "BGRA8_TYPELESS");
    probe(device, DXGI_FORMAT_B8G8R8A8_UNORM, "BGRA8");
    probe(device, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, "BGRA8_SRGB");
    probe(device, DXGI_FORMAT_B8G8R8X8_TYPELESS, "BGRX8_TYPELESS");
    probe(device, DXGI_FORMAT_B8G8R8X8_UNORM, "BGRX8");
    probe(device, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB, "BGRX8_SRGB");
    probe(device, DXGI_FORMAT_R32G8X24_TYPELESS, "D32S8_TYPELESS");
    probe(device, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, "D32S8_TARGET");
    probe(device, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, "D32S8_DEPTH_VIEW");
    probe(device, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, "D32S8_STENCIL_VIEW");
    probe(device, DXGI_FORMAT_R24G8_TYPELESS, "D24S8_TYPELESS");
    probe(device, DXGI_FORMAT_D24_UNORM_S8_UINT, "D24S8_TARGET");
    probe(device, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, "D24S8_DEPTH_VIEW");
    probe(device, DXGI_FORMAT_X24_TYPELESS_G8_UINT, "D24S8_STENCIL_VIEW");
    probe(device, DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM, "XR_BIAS");
    probe_rgba_family_views(device);

    ID3D11DeviceContext_Release(context);
    ID3D11Device_Release(device);
    IDXGIAdapter1_Release(adapter);
    IDXGIFactory2_Release(factory);
    return 0;
}
