/*
 * Does the COMPUTE pipeline actually execute?
 *
 * Render and compute are separate submission shapes on this driver, so a
 * working triangle says nothing about a working Dispatch.  This probe compiles
 * a real CS, writes a checkable function of the thread id into a UAV buffer,
 * dispatches, reads back and verifies every element.  A wrong-but-nonzero
 * result is distinguishable from "never ran" (all zero).
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include <string.h>

typedef HRESULT (WINAPI *PFN_D3DCOMPILE)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

#define N 1024u

static const char *g_cs =
    "RWStructuredBuffer<uint> Out : register(u0);\n"
    "[numthreads(64,1,1)]\n"
    "void CSMain(uint3 tid : SV_DispatchThreadID) {\n"
    "  Out[tid.x] = tid.x * 3u + 7u;\n"
    "}\n";

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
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

    D3D11_BUFFER_DESC bd = {0};
    bd.ByteWidth = N * 4u;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 4;
    ID3D11Buffer *buf = NULL;
    hr = ID3D11Device_CreateBuffer(dev, &bd, NULL, &buf);
    printf("CreateBuffer(uav) hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 5;

    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {0};
    ud.Format = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = N;
    ID3D11UnorderedAccessView *uav = NULL;
    hr = ID3D11Device_CreateUnorderedAccessView(dev, (ID3D11Resource *)buf, &ud, &uav);
    printf("CreateUAV hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 6;

    ID3D11DeviceContext_CSSetShader(ctx, cso, NULL, 0);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(ctx, 0, 1, &uav, NULL);
    ID3D11DeviceContext_Dispatch(ctx, N / 64u, 1, 1);
    ID3D11DeviceContext_Flush(ctx);

    D3D11_BUFFER_DESC sd = {0};
    sd.ByteWidth = N * 4u;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    sd.StructureByteStride = 4;
    ID3D11Buffer *stg = NULL;
    hr = ID3D11Device_CreateBuffer(dev, &sd, NULL, &stg);
    if (FAILED(hr)) { printf("CreateBuffer(staging) hr=0x%08lx\n", (unsigned long)hr); return 7; }
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)buf);
    ID3D11DeviceContext_Flush(ctx);

    D3D11_MAPPED_SUBRESOURCE map = {0};
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &map);
    printf("Map hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 8;

    const unsigned int *v = (const unsigned int *)map.pData;
    unsigned long good = 0, zero = 0, bad = 0;
    unsigned int first_bad_i = 0, first_bad_v = 0;
    for (unsigned int i = 0; i < N; i++) {
        unsigned int expect = i * 3u + 7u;
        if (v[i] == expect) good++;
        else if (v[i] == 0u) zero++;
        else { if (!bad) { first_bad_i = i; first_bad_v = v[i]; } bad++; }
    }
    printf("elements: good=%lu zero=%lu wrong=%lu (n=%u)\n", good, zero, bad, N);
    if (bad) printf("first wrong: [%u] = %u (expected %u)\n",
                    first_bad_i, first_bad_v, first_bad_i * 3u + 7u);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);
    /* Do NOT call all-zero "never ran". MEASURED 2026-08-19: with an all-zero
     * readback the driver reported COMPLETION_PROGRESS pipe=2 work=22/22/22,
     * i.e. doneptr==rptr==wptr -- the firmware CONSUMED and completed the
     * compute work. All-zero here means the results never became CPU-visible,
     * which is a writeback/coherency question, not an execution one. Check
     * COMPLETION_PROGRESS pipe=2 before blaming the dispatch. */
    printf("VERDICT: %s\n",
           good == N ? "GPU COMPUTE WORKS (all elements correct)"
                     : (zero == N
                            ? "ALL ZERO -- results not CPU-visible (check "
                              "COMPLETION_PROGRESS pipe=2: if doneptr==wptr the "
                              "firmware DID run it)"
                            : "COMPUTE WRONG RESULTS"));
    return 0;
}
