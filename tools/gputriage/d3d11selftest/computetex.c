/*
 * Compute-to-TEXTURE discriminator.
 *
 * computeprobe.c writes a structured BUFFER UAV and reads back all zeros, even
 * though COMPLETION_PROGRESS shows the firmware consumed the work
 * (doneptr==rptr==wptr).  trirender.c writes a TEXTURE render target and reads
 * back correctly through CopyResource->staging->Map.
 *
 * The difference between them is the readback surface, not the GPU.  This probe
 * keeps the compute dispatch and swaps the destination to a Texture2D UAV read
 * back by trirender's proven path.  Pixels present => compute executes and the
 * bug is buffer-shadow writeback.  Still zero => the problem is not surface
 * specific.
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include <string.h>

typedef HRESULT (WINAPI *PFN_D3DCOMPILE)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static const char *g_cs =
    "RWTexture2D<float4> Out : register(u0);\n"
    "[numthreads(8,8,1)]\n"
    "void CSMain(uint3 tid : SV_DispatchThreadID) {\n"
    "  Out[tid.xy] = float4((tid.x & 255) / 255.0, (tid.y & 255) / 255.0, 0.75, 1.0);\n"
    "}\n";

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const int W = 256, H = 256;
    HMODULE dc = LoadLibraryA("D3DCompiler_47.dll");
    PFN_D3DCOMPILE pD3DCompile = dc ? (PFN_D3DCOMPILE)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!pD3DCompile) { printf("FAIL: no D3DCompile\n"); return 1; }

    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = 0;
    D3D_FEATURE_LEVEL want[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                                   want, 2, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    printf("D3D11CreateDevice hr=0x%08lx fl=0x%x\n", (unsigned long)hr, (unsigned)fl);
    if (FAILED(hr)) return 2;

    ID3DBlob *cs = NULL, *err = NULL;
    hr = pD3DCompile(g_cs, strlen(g_cs), "cs", NULL, NULL, "CSMain", "cs_5_0", 0, 0, &cs, &err);
    printf("compile CS hr=0x%08lx%s\n", (unsigned long)hr,
           (FAILED(hr) && err) ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
    if (FAILED(hr)) return 3;
    ID3D11ComputeShader *cso = NULL;
    hr = ID3D11Device_CreateComputeShader(dev, ID3D10Blob_GetBufferPointer(cs),
                                          ID3D10Blob_GetBufferSize(cs), NULL, &cso);
    printf("CreateComputeShader hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 4;

    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *tex = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &tex);
    printf("CreateTexture2D(uav) hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 5;

    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {0};
    ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    ID3D11UnorderedAccessView *uav = NULL;
    hr = ID3D11Device_CreateUnorderedAccessView(dev, (ID3D11Resource *)tex, &ud, &uav);
    printf("CreateUAV(tex) hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 6;

    ID3D11DeviceContext_CSSetShader(ctx, cso, NULL, 0);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(ctx, 0, 1, &uav, NULL);
    ID3D11DeviceContext_Dispatch(ctx, (UINT)(W / 8), (UINT)(H / 8), 1);
    ID3D11DeviceContext_Flush(ctx);

    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *stg = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &stg);
    if (FAILED(hr)) { printf("CreateTexture2D(staging) hr=0x%08lx\n", (unsigned long)hr); return 7; }
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)tex);
    ID3D11DeviceContext_Flush(ctx);

    D3D11_MAPPED_SUBRESOURCE map = {0};
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &map);
    printf("Map hr=0x%08lx pitch=%u\n", (unsigned long)hr, (unsigned)map.RowPitch);
    if (FAILED(hr)) return 8;

    const unsigned char *p = (const unsigned char *)map.pData;
    unsigned long nonzero = 0, correct = 0;
    unsigned orall = 0;
    for (int y = 0; y < H; y++) {
        const unsigned char *r = p + (size_t)y * map.RowPitch;
        for (int x = 0; x < W; x++) {
            unsigned char R = r[x*4+0], G = r[x*4+1], B = r[x*4+2];
            orall |= R | G | B;
            if (R || G || B) nonzero++;
            if (R == (unsigned char)x && G == (unsigned char)y) correct++;
        }
    }
    printf("pixels: nonzero=%lu correct=%lu of %d byte_or=0x%02x\n",
           nonzero, correct, W * H, orall & 0xff);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);
    printf("VERDICT: %s\n",
           correct > (unsigned long)(W * H) / 2
               ? "COMPUTE-TO-TEXTURE WORKS (results are CPU-visible)"
               : (nonzero == 0
                      ? "ALL ZERO -- not surface specific; matches the buffer "
                        "UAV result, so the firmware ran it and the results are "
                        "not CPU-visible"
                      : "PARTIAL/WRONG"));
    return 0;
}
