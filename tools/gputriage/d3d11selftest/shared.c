/*
 * Does a SHARED surface carry its pixels?
 *
 * DWM composes through this stack (dxvk_d3d11 + vulkan_asahi are loaded in
 * dwm.exe) and rendering itself is provably correct, yet the surface the
 * present path reads is all zeros.  The step in between is the shared
 * allocation: DWM renders, then hands the result over through a shared
 * handle.  This isolates exactly that, with no compositor and no kernel
 * present path involved.
 *
 * Clear a shared render target to 0x20/0x40/0xC0 (BGRA), reopen it through its
 * shared handle, copy the REOPENED view to staging and read it back.  If the
 * reopened view is empty while the direct readback is correct, the sharing is
 * where the desktop's pixels are lost.
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <string.h>

static const char *g_sample_hlsl =
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD; };\n"
    "V VSMain(uint id : SV_VertexID) {\n"
    "  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
    "  float2 u[3] = { float2(0,1), float2(0,-1), float2(2,1) };\n"
    "  V o; o.pos=float4(p[id],0,1); o.uv=u[id]; return o;\n"
    "}\n"
    "Texture2D tex : register(t0); SamplerState samp : register(s0);\n"
    "float4 PSMain(V i) : SV_Target { return tex.SampleLevel(samp,i.uv,0); }\n";

static unsigned long count_exact(const unsigned char *p, unsigned pitch)
{
    unsigned long n = 0;
    for (unsigned y = 0; y < 256; y++)
        for (unsigned x = 0; x < 256; x++) {
            const unsigned char *px = p + (size_t)y * pitch + x * 4;
            if (px[0] == 0x20 && px[1] == 0x40 && px[2] == 0xc0) n++;
        }
    return n;
}

/*
 * Cross-process mode.  The same-process reopen proved nothing about the case
 * that matters: an application shares a surface and a DIFFERENT process (DWM)
 * opens it.  With a name, the child opens it by name exactly as a compositor
 * would.
 *   shared.exe            -> parent: create, clear, share by name, spawn child
 *   shared.exe --child    -> open by name, copy to staging, report pixels
 */
static int run_child(void)
{
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = 0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0,
                                   D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) { printf("child device hr=0x%08lx\n", (unsigned long)hr); return 1; }
    ID3D11Device1 *dev1 = NULL;
    hr = ID3D11Device_QueryInterface(dev, &IID_ID3D11Device1, (void **)&dev1);
    if (FAILED(hr)) { printf("child QI hr=0x%08lx\n", (unsigned long)hr); return 2; }
    ID3D11Texture2D *opened = NULL;
    hr = ID3D11Device1_OpenSharedResourceByName(
        dev1, L"Global\\AuroraSharedProbe", DXGI_SHARED_RESOURCE_READ,
        &IID_ID3D11Texture2D, (void **)&opened);
    printf("child OpenSharedResourceByName hr=0x%08lx %s\n", (unsigned long)hr,
           SUCCEEDED(hr) ? "" : "<-- CROSS-PROCESS OPEN REFUSED");
    if (FAILED(hr)) return 3;
    D3D11_TEXTURE2D_DESC td = {0};
    ID3D11Texture2D_GetDesc(opened, &td);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.MiscFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *stg = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &stg);
    if (FAILED(hr)) { printf("child staging hr=0x%08lx\n", (unsigned long)hr); return 4; }
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)opened);
    ID3D11DeviceContext_Flush(ctx);
    D3D11_MAPPED_SUBRESOURCE m = {0};
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr)) { printf("child map hr=0x%08lx\n", (unsigned long)hr); return 5; }
    unsigned long n = count_exact(m.pData, m.RowPitch);
    printf("child exact pixels via cross-process open: %lu/65536\n", n);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);

    ID3D11ShaderResourceView *srv = NULL;
    hr = ID3D11Device_CreateShaderResourceView(
        dev, (ID3D11Resource *)opened, NULL, &srv);
    printf("child CreateSRV(imported) hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 6;

    ID3DBlob *vsb = NULL, *psb = NULL, *errors = NULL;
    hr = D3DCompile(g_sample_hlsl, strlen(g_sample_hlsl), "shared-sample",
                    NULL, NULL, "VSMain", "vs_5_0", 0, 0, &vsb, &errors);
    printf("child compile VS hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 7;
    hr = D3DCompile(g_sample_hlsl, strlen(g_sample_hlsl), "shared-sample",
                    NULL, NULL, "PSMain", "ps_5_0", 0, 0, &psb, &errors);
    printf("child compile PS hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 8;

    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    hr = ID3D11Device_CreateVertexShader(
        dev, ID3D10Blob_GetBufferPointer(vsb),
        ID3D10Blob_GetBufferSize(vsb), NULL, &vs);
    if (FAILED(hr)) return 9;
    hr = ID3D11Device_CreatePixelShader(
        dev, ID3D10Blob_GetBufferPointer(psb),
        ID3D10Blob_GetBufferSize(psb), NULL, &ps);
    if (FAILED(hr)) return 10;

    D3D11_TEXTURE2D_DESC out_desc = td;
    out_desc.Usage = D3D11_USAGE_DEFAULT;
    out_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    out_desc.CPUAccessFlags = 0;
    ID3D11Texture2D *sampled = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &out_desc, NULL, &sampled);
    if (FAILED(hr)) return 11;
    ID3D11RenderTargetView *rtv = NULL;
    hr = ID3D11Device_CreateRenderTargetView(
        dev, (ID3D11Resource *)sampled, NULL, &rtv);
    if (FAILED(hr)) return 12;

    D3D11_SAMPLER_DESC sd = {0};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState *sampler = NULL;
    hr = ID3D11Device_CreateSamplerState(dev, &sd, &sampler);
    if (FAILED(hr)) return 13;

    D3D11_VIEWPORT vp = {0, 0, 256, 256, 0, 1};
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(
        ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &srv);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &sampler);
    ID3D11DeviceContext_Draw(ctx, 3, 0);
    ID3D11DeviceContext_CopyResource(
        ctx, (ID3D11Resource *)stg, (ID3D11Resource *)sampled);
    ID3D11DeviceContext_Flush(ctx);
    hr = ID3D11DeviceContext_Map(
        ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr)) return 14;
    unsigned long sampled_n = count_exact(m.pData, m.RowPitch);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);
    printf("child exact pixels via shader sample: %lu/65536\n", sampled_n);
    printf("CHILD VERDICT: %s\n", n == 65536 ? "CROSS-PROCESS SHARING CARRIES PIXELS"
                                              : "CROSS-PROCESS SHARED VIEW IS EMPTY/WRONG");
    printf("CHILD SAMPLE VERDICT: %s\n",
           sampled_n == 65536 ? "CROSS-PROCESS SHADER SAMPLING CARRIES PIXELS"
                              : "CROSS-PROCESS SHADER SAMPLE IS EMPTY/WRONG");
    return sampled_n == 65536 ? 0 : 15;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--child") == 0) return run_child();
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = 0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0,
                                   D3D11_SDK_VERSION, &dev, &fl, &ctx);
    printf("device hr=0x%08lx fl=0x%x\n", (unsigned long)hr, (unsigned)fl);
    if (FAILED(hr)) return 1;

    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = 256; td.Height = 256; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
    ID3D11Texture2D *rt = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt);
    printf("shared texture hr=0x%08lx %s\n", (unsigned long)hr,
           SUCCEEDED(hr) ? "" : "<-- cannot even create a shared surface");
    if (FAILED(hr)) return 2;

    ID3D11RenderTargetView *rtv = NULL;
    hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv);
    if (FAILED(hr)) { printf("rtv hr=0x%08lx\n", (unsigned long)hr); return 3; }
    const float c[4] = { 0.75294f, 0.25098f, 0.12549f, 1.0f };
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, c);
    ID3D11DeviceContext_Flush(ctx);

    IDXGIResource1 *res = NULL;
    hr = ID3D11Texture2D_QueryInterface(rt, &IID_IDXGIResource1, (void **)&res);
    printf("QI IDXGIResource1 hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 4;
    HANDLE h = NULL;
    hr = IDXGIResource1_CreateSharedHandle(res, NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, L"Global\\AuroraSharedProbe", &h);
    printf("CreateSharedHandle hr=0x%08lx handle=%p %s\n", (unsigned long)hr, h,
           SUCCEEDED(hr) ? "" : "<-- sharing refused");
    if (FAILED(hr)) return 5;

    ID3D11Device1 *dev1 = NULL;
    hr = ID3D11Device_QueryInterface(dev, &IID_ID3D11Device1, (void **)&dev1);
    if (FAILED(hr)) { printf("QI ID3D11Device1 hr=0x%08lx\n", (unsigned long)hr); return 6; }
    ID3D11Texture2D *opened = NULL;
    hr = ID3D11Device1_OpenSharedResource1(dev1, h, &IID_ID3D11Texture2D, (void **)&opened);
    printf("OpenSharedResource1 hr=0x%08lx %s\n", (unsigned long)hr,
           SUCCEEDED(hr) ? "" : "<-- cannot reopen the shared surface");
    if (FAILED(hr)) return 7;

    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.MiscFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *stg = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &stg);
    if (FAILED(hr)) { printf("staging hr=0x%08lx\n", (unsigned long)hr); return 8; }

    D3D11_MAPPED_SUBRESOURCE m = {0};
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)rt);
    ID3D11DeviceContext_Flush(ctx);
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m);
    unsigned long direct = SUCCEEDED(hr) ? count_exact(m.pData, m.RowPitch) : 0;
    if (SUCCEEDED(hr)) ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);

    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)opened);
    ID3D11DeviceContext_Flush(ctx);
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m);
    unsigned long viaShared = SUCCEEDED(hr) ? count_exact(m.pData, m.RowPitch) : 0;
    if (SUCCEEDED(hr)) ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);

    printf("exact pixels: direct=%lu/65536  via_shared_handle=%lu/65536\n", direct, viaShared);
    {
        char cmd[512];
        STARTUPINFOA si = { sizeof(si) };
        PROCESS_INFORMATION pi = {0};
        snprintf(cmd, sizeof(cmd), "\"%s\" --child", argv[0]);
        if (CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 20000);
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        } else {
            printf("child spawn failed %lu\n", GetLastError());
        }
    }
    printf("VERDICT: %s\n",
           direct == 65536 && viaShared == 65536 ? "SHARED SURFACES CARRY PIXELS"
           : direct == 65536 ? "SHARING LOSES THE PIXELS (render fine, shared view empty)"
                             : "render itself failed on a shared-capable surface");
    return 0;
}
