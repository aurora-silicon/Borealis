/*
 * Does a SCANOUT-SHAPED surface actually receive GPU writes?
 *
 * The kernel reads every presented allocation as byte-zero -- including
 * through the GPU's own page tables -- while an ordinary offscreen target
 * reads back pixel-exact.  The difference between those two cases is the
 * Aurora linear-export shape: full-screen, tight-linear, shareable, the
 * surface Triton turns into a NATIVE/IsLinearScanout resource.
 *
 * Create exactly that surface, clear it to 0x20/0x40/0xC0 (BGRA), and read it
 * back through a staging copy.  Exact readback means the GPU does write these
 * surfaces and the kernel is looking at different memory; zero readback means
 * rendering into this shape never lands anywhere at all.
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11_1.h>
#include <stdio.h>

#define AURORA_LINEAR_EXPORT 0x40000000u

int main(void)
{
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = 0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0,
                                   D3D11_SDK_VERSION, &dev, &fl, &ctx);
    printf("device hr=0x%08lx fl=0x%x\n", (unsigned long)hr, (unsigned)fl);
    if (FAILED(hr)) return 1;

    const UINT W = 3024, H = 1964;
    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | AURORA_LINEAR_EXPORT;

    ID3D11Texture2D *rt = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt);
    printf("linear-export %ux%u hr=0x%08lx %s\n", W, H, (unsigned long)hr,
           SUCCEEDED(hr) ? "" : "<-- refused");
    if (FAILED(hr)) {
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt);
        printf("plain shared fallback hr=0x%08lx\n", (unsigned long)hr);
        if (FAILED(hr)) return 2;
    }

    ID3D11RenderTargetView *rtv = NULL;
    hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv);
    printf("rtv hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 3;
    const float c[4] = { 0.75294f, 0.25098f, 0.12549f, 1.0f };
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, c);
    ID3D11DeviceContext_Flush(ctx);

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.MiscFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *stg = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &sd, NULL, &stg);
    if (FAILED(hr)) { printf("staging hr=0x%08lx\n", (unsigned long)hr); return 4; }
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)rt);
    ID3D11DeviceContext_Flush(ctx);

    D3D11_MAPPED_SUBRESOURCE m = {0};
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr)) { printf("map hr=0x%08lx\n", (unsigned long)hr); return 5; }
    unsigned long exact = 0, nonzero = 0, sampled = 0;
    for (UINT y = 0; y < H; y += 16) {
        const unsigned char *row = (const unsigned char *)m.pData + (size_t)y * m.RowPitch;
        for (UINT x = 0; x < W; x += 16) {
            const unsigned char *px = row + (size_t)x * 4;
            sampled++;
            if (px[0] | px[1] | px[2] | px[3]) nonzero++;
            if (px[0] == 0x20 && px[1] == 0x40 && px[2] == 0xc0) exact++;
        }
    }
    printf("first pixel BGRA = %02x %02x %02x %02x\n",
           ((unsigned char *)m.pData)[0], ((unsigned char *)m.pData)[1],
           ((unsigned char *)m.pData)[2], ((unsigned char *)m.pData)[3]);
    printf("sampled=%lu nonzero=%lu exact=%lu\n", sampled, nonzero, exact);
    printf("VERDICT: %s\n", exact == sampled
           ? "SCANOUT-SHAPED SURFACE RECEIVES GPU WRITES (kernel reads other memory)"
           : nonzero == 0 ? "SCANOUT-SHAPED SURFACE NEVER RECEIVES WRITES"
                          : "PARTIAL");
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);
    return 0;
}
