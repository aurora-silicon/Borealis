/*
 * Does the GPU actually RENDER -- shaders, rasteriser and all?
 *
 * rtread.c only clears a render target, which never runs a shader or the
 * rasteriser.  This probe compiles a real VS/PS with D3DCompiler_47, draws a
 * triangle over a cleared background, reads the result back and writes a BMP.
 * A correct run produces an image with BOTH the clear colour and the triangle
 * colour present, and the coverage percentage tells them apart.
 *
 * Usage: trirender.exe [out.bmp]
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include <string.h>

typedef HRESULT (WINAPI *PFN_D3DCOMPILE)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static const char *g_hlsl =
    "struct VSOut { float4 pos : SV_Position; float3 col : COLOR; };\n"
    "VSOut VSMain(uint id : SV_VertexID) {\n"
    "  float2 p[3] = { float2(0.0, 0.8), float2(0.8, -0.7), float2(-0.8, -0.7) };\n"
    "  float3 c[3] = { float3(1,0,0), float3(0,1,0), float3(0,0,1) };\n"
    "  VSOut o; o.pos = float4(p[id], 0, 1); o.col = c[id]; return o;\n"
    "}\n"
    "float4 PSMain(VSOut i) : SV_Target { return float4(i.col, 1); }\n";

static int write_bmp(const char *path, const unsigned char *bgra, int w, int h, int pitch)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int row = w * 3, pad = (4 - (row % 4)) % 4, img = (row + pad) * h;
    unsigned char fh[14] = {'B','M'}, ih[40] = {40};
    unsigned int fsz = 14 + 40 + img, off = 54;
    memcpy(fh + 2, &fsz, 4); memcpy(fh + 10, &off, 4);
    memcpy(ih + 4, &w, 4); memcpy(ih + 8, &h, 4);
    ih[12] = 1; ih[14] = 24; memcpy(ih + 20, &img, 4);
    fwrite(fh, 1, 14, f); fwrite(ih, 1, 40, f);
    unsigned char z[3] = {0};
    for (int y = h - 1; y >= 0; y--) {
        const unsigned char *p = bgra + (size_t)y * pitch;
        for (int x = 0; x < w; x++) fwrite(p + x * 4, 1, 3, f);
        if (pad) fwrite(z, 1, pad, f);
    }
    fclose(f);
    return 1;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *out = (argc > 1) ? argv[1] : "C:\\aurora\\logs\\triangle.bmp";
    const int W = 512, H = 512;

    HMODULE dc = LoadLibraryA("D3DCompiler_47.dll");
    if (!dc) { printf("FAIL: no D3DCompiler_47.dll\n"); return 1; }
    PFN_D3DCOMPILE pD3DCompile = (PFN_D3DCOMPILE)(void *)GetProcAddress(dc, "D3DCompile");
    if (!pD3DCompile) { printf("FAIL: no D3DCompile export\n"); return 1; }

    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = 0;
    D3D_FEATURE_LEVEL want[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                                   want, 2, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    printf("D3D11CreateDevice hr=0x%08lx fl=0x%x\n", (unsigned long)hr, (unsigned)fl);
    if (FAILED(hr)) return 2;

    ID3DBlob *vs = NULL, *ps = NULL, *err = NULL;
    hr = pD3DCompile(g_hlsl, strlen(g_hlsl), "tri", NULL, NULL, "VSMain", "vs_5_0", 0, 0, &vs, &err);
    printf("compile VS hr=0x%08lx%s\n", (unsigned long)hr,
           (FAILED(hr) && err) ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
    if (FAILED(hr)) return 3;
    hr = pD3DCompile(g_hlsl, strlen(g_hlsl), "tri", NULL, NULL, "PSMain", "ps_5_0", 0, 0, &ps, &err);
    printf("compile PS hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 3;

    ID3D11VertexShader *vso = NULL; ID3D11PixelShader *pso = NULL;
    hr = ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vs),
                                         ID3D10Blob_GetBufferSize(vs), NULL, &vso);
    printf("CreateVertexShader hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 4;
    hr = ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(ps),
                                        ID3D10Blob_GetBufferSize(ps), NULL, &pso);
    printf("CreatePixelShader hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 4;

    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt);
    printf("CreateTexture2D(rt) hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 5;
    ID3D11RenderTargetView *rtv = NULL;
    hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv);
    if (FAILED(hr)) { printf("CreateRTV hr=0x%08lx\n", (unsigned long)hr); return 5; }

    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)W, (float)H, 0.0f, 1.0f };
    const float clear[4] = { 0.125f, 0.125f, 0.25f, 1.0f };
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_VSSetShader(ctx, vso, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, pso, NULL, 0);
    ID3D11DeviceContext_Draw(ctx, 3, 0);
    ID3D11DeviceContext_Flush(ctx);

    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *stg = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &stg);
    if (FAILED(hr)) { printf("CreateTexture2D(staging) hr=0x%08lx\n", (unsigned long)hr); return 6; }
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)rt);
    ID3D11DeviceContext_Flush(ctx);

    D3D11_MAPPED_SUBRESOURCE map = {0};
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &map);
    printf("Map hr=0x%08lx pitch=%u\n", (unsigned long)hr, (unsigned)map.RowPitch);
    if (FAILED(hr)) return 7;

    const unsigned char *p = (const unsigned char *)map.pData;
    unsigned long clearpx = 0, tripx = 0, other = 0;
    unsigned int orall = 0;
    for (int y = 0; y < H; y++) {
        const unsigned char *r = p + (size_t)y * map.RowPitch;
        for (int x = 0; x < W; x++) {
            unsigned char b = r[x*4+0], g = r[x*4+1], rd = r[x*4+2];
            orall |= b | g | rd;
            if (b > 0x50 && rd < 0x50 && g < 0x50) clearpx++;
            else if (b > 0x10 || g > 0x10 || rd > 0x10) tripx++;
            else other++;
        }
    }
    printf("pixels: clear=%lu triangle=%lu dark=%lu byte_or=0x%02x\n",
           clearpx, tripx, other, orall & 0xff);
    int ok = write_bmp(out, p, W, H, (int)map.RowPitch);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);
    printf("bmp %s -> %s\n", ok ? "written" : "FAILED", out);
    printf("VERDICT: %s\n",
           (tripx > 1000 && clearpx > 1000) ? "GPU RENDER WORKS (triangle + clear both present)"
                                            : "SUSPECT (expected both a triangle and a clear region)");
    return 0;
}
