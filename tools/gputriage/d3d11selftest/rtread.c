/*
 * Does the GPU actually render?
 *
 * The present path can report success end to end while the panel stays black,
 * because every stage faithfully moves a surface that contains nothing.  This
 * probe removes the swapchain, the compositor and scanout from the question:
 * clear an offscreen render target to a known colour, copy it to a staging
 * texture, map it and read the bytes back on the CPU.
 *
 * Expected colour is 0x20, 0x40, 0xC0 (BGRA) so no channel is 0 or 255 and a
 * partially-working path cannot be mistaken for a correct one.
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>

int main(void)
{
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = 0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                                   NULL, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    printf("D3D11CreateDevice hr=0x%08lx fl=0x%x\n", (unsigned long)hr, (unsigned)fl);
    if (FAILED(hr)) return 1;

    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = 256; td.Height = 256; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt);
    printf("CreateTexture2D(rt) hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 2;

    ID3D11RenderTargetView *rtv = NULL;
    hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv);
    printf("CreateRTV hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 3;

    const float c[4] = { 0.75294f, 0.25098f, 0.12549f, 1.0f }; /* R=0xC0 G=0x40 B=0x20 */
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, c);

    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *stg = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &stg);
    printf("CreateTexture2D(staging) hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 4;

    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)rt);
    ID3D11DeviceContext_Flush(ctx);

    D3D11_MAPPED_SUBRESOURCE map = {0};
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &map);
    printf("Map hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 5;

    const unsigned char *p = (const unsigned char *)map.pData;
    unsigned long nonzero = 0, matching = 0;
    for (unsigned y = 0; y < 256; y++) {
        const unsigned char *row = p + (size_t)y * map.RowPitch;
        for (unsigned x = 0; x < 256; x++) {
            const unsigned char *px = row + x * 4;
            if (px[0] | px[1] | px[2] | px[3]) nonzero++;
            if (px[0] == 0x20 && px[1] == 0x40 && px[2] == 0xc0) matching++;
        }
    }
    printf("first pixel BGRA = %02x %02x %02x %02x\n", p[0], p[1], p[2], p[3]);
    printf("nonzero=%lu/65536  exact_match=%lu/65536\n", nonzero, matching);
    printf("VERDICT: %s\n",
           matching == 65536 ? "GPU RENDERS CORRECTLY (clear landed, readback exact)"
           : nonzero == 0 ? "GPU PRODUCED NOTHING (surface entirely zero)"
                          : "PARTIAL/WRONG CONTENT");
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);
    return 0;
}
