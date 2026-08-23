/*
 * Copyright (c) 2026 Aurora Silicon
 * d3dprobe -- headless Direct3D probe for DXVK / vkd3d-proton validation.
 *
 * Companion to vkprobe.c. Same philosophy: create NO window and NO swapchain,
 * so the translation layer itself is exercised and nothing else.
 *
 * This exists because our first attempt to validate the D3D stack used
 * `d3d11-triangle.exe`, which hung indefinitely over SSH -- it is a GUI program
 * and an SSH session has no interactive desktop. That tells us nothing about
 * whether DXVK works. Device creation, adapter enumeration and capability
 * queries need no desktop at all, so they are what we test here.
 *
 * Every DLL is loaded by EXPLICIT ABSOLUTE PATH rather than by name. That is
 * deliberate: `dxgi.dll` and `d3d11.dll` also exist in System32, and loading by
 * name risks silently validating Microsoft's implementation instead of ours.
 * Loading by path guarantees the binaries under test are the ones we built.
 *
 * Exit codes: 0 all probed layers OK, 2 a DLL failed to load,
 * 3 a required export was missing, 4 a device/factory creation call failed.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <dxgi.h>
#include <d3d11.h>
#include <d3d12.h>
#include <stdio.h>
#include <string.h>

static int g_fail = 0;

static void put_wide(const WCHAR *w)
{
    char buf[512] = {0};
    WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, (int)sizeof buf - 1, NULL, NULL);
    fputs(buf, stdout);
}

/* Resolve a DLL next to this executable, so the probe works regardless of the
 * caller's current directory -- SSH sessions land in the user profile, and a
 * relative load would then silently miss the bundle and fall through to
 * System32, which is the exact confusion this program exists to avoid. */
static HMODULE load_sibling(const char *dll)
{
    char path[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return NULL;
    char *slash = strrchr(path, '\\');
    if (!slash) return NULL;
    slash[1] = '\0';
    if (strlen(path) + strlen(dll) >= MAX_PATH) return NULL;
    strcat(path, dll);

    HMODULE h = LoadLibraryA(path);
    printf("%-12s %s\n", dll, h ? path : "LOAD FAILED");
    if (!h) printf("             GetLastError=%lu\n", GetLastError());
    return h;
}

static const char *fl_name(D3D_FEATURE_LEVEL fl)
{
    switch (fl) {
    case D3D_FEATURE_LEVEL_12_1: return "12_1";
    case D3D_FEATURE_LEVEL_12_0: return "12_0";
    case D3D_FEATURE_LEVEL_11_1: return "11_1";
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    case D3D_FEATURE_LEVEL_10_1: return "10_1";
    case D3D_FEATURE_LEVEL_10_0: return "10_0";
    case D3D_FEATURE_LEVEL_9_3:  return "9_3";
    default: return "?";
    }
}

typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_D3D11CreateDevice)(IDXGIAdapter *, D3D_DRIVER_TYPE,
    HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT,
    ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
typedef HRESULT (WINAPI *PFN_D3D12CreateDevice_)(IUnknown *, D3D_FEATURE_LEVEL,
    REFIID, void **);

static void probe_dxgi(void)
{
    printf("\n=== DXGI ===\n");
    HMODULE h = load_sibling("dxgi.dll");
    if (!h) { g_fail = 2; return; }

    PFN_CreateDXGIFactory1 create =
        (PFN_CreateDXGIFactory1)(void *)GetProcAddress(h, "CreateDXGIFactory1");
    if (!create) { printf("  no CreateDXGIFactory1 export\n"); g_fail = 3; return; }

    IDXGIFactory1 *factory = NULL;
    HRESULT hr = create(&IID_IDXGIFactory1, (void **)&factory);
    if (FAILED(hr) || !factory) {
        printf("  CreateDXGIFactory1 -> 0x%08lx\n", (unsigned long)hr);
        g_fail = 4; return;
    }
    printf("  factory: created\n");

    for (UINT i = 0;; i++) {
        IDXGIAdapter1 *ad = NULL;
        if (IDXGIFactory1_EnumAdapters1(factory, i, &ad) != S_OK) break;
        DXGI_ADAPTER_DESC1 d;
        memset(&d, 0, sizeof d);
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(ad, &d))) {
            printf("  adapter %u: ", i);
            put_wide(d.Description);
            printf("\n    vendor 0x%04x device 0x%04x  vram %.0f MiB  flags 0x%x\n",
                   d.VendorId, d.DeviceId,
                   (double)d.DedicatedVideoMemory / (1024.0 * 1024.0), d.Flags);
        }
        IDXGIAdapter1_Release(ad);
    }
    IDXGIFactory1_Release(factory);
}

static void probe_d3d11(void)
{
    printf("\n=== D3D11 (DXVK) ===\n");
    HMODULE h = load_sibling("d3d11.dll");
    if (!h) { g_fail = 2; return; }

    PFN_D3D11CreateDevice create =
        (PFN_D3D11CreateDevice)(void *)GetProcAddress(h, "D3D11CreateDevice");
    if (!create) { printf("  no D3D11CreateDevice export\n"); g_fail = 3; return; }

    static const D3D_FEATURE_LEVEL want[] = {
        D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
    };
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL got = 0;

    /* NULL adapter + DRIVER_TYPE_HARDWARE: let the layer pick. Passing an
     * adapter would require DRIVER_TYPE_UNKNOWN and couples this to DXGI. */
    HRESULT hr = create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                        want, (UINT)(sizeof want / sizeof want[0]),
                        D3D11_SDK_VERSION, &dev, &got, &ctx);
    if (FAILED(hr) || !dev) {
        printf("  D3D11CreateDevice -> 0x%08lx\n", (unsigned long)hr);
        g_fail = 4; return;
    }
    printf("  device: created, feature level %s\n", fl_name(got));

    D3D11_FEATURE_DATA_THREADING th;
    memset(&th, 0, sizeof th);
    if (SUCCEEDED(ID3D11Device_CheckFeatureSupport(dev, D3D11_FEATURE_THREADING,
                                                   &th, sizeof th)))
        printf("  threading: concurrent-creates=%d command-lists=%d\n",
               (int)th.DriverConcurrentCreates, (int)th.DriverCommandLists);

    if (ctx) ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
}

static void probe_d3d12(void)
{
    printf("\n=== D3D12 (vkd3d-proton) ===\n");
    HMODULE h = load_sibling("d3d12.dll");
    if (!h) { g_fail = 2; return; }

    PFN_D3D12CreateDevice_ create =
        (PFN_D3D12CreateDevice_)(void *)GetProcAddress(h, "D3D12CreateDevice");
    if (!create) { printf("  no D3D12CreateDevice export\n"); g_fail = 3; return; }

    ID3D12Device *dev = NULL;
    HRESULT hr = create(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device,
                        (void **)&dev);
    if (FAILED(hr) || !dev) {
        printf("  D3D12CreateDevice -> 0x%08lx\n", (unsigned long)hr);
        g_fail = 4; return;
    }
    printf("  device: created\n");
    printf("  node count: %u\n", ID3D12Device_GetNodeCount(dev));

    D3D12_FEATURE_DATA_FEATURE_LEVELS fls;
    static const D3D_FEATURE_LEVEL cand[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1,
    };
    memset(&fls, 0, sizeof fls);
    fls.NumFeatureLevels = (UINT)(sizeof cand / sizeof cand[0]);
    fls.pFeatureLevelsRequested = cand;
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev,
            D3D12_FEATURE_FEATURE_LEVELS, &fls, sizeof fls)))
        printf("  max feature level: %s\n", fl_name(fls.MaxSupportedFeatureLevel));

    D3D12_FEATURE_DATA_D3D12_OPTIONS o;
    memset(&o, 0, sizeof o);
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS,
                                                   &o, sizeof o))) {
        printf("  resource binding tier: %d\n", (int)o.ResourceBindingTier);
        printf("  tiled resources tier : %d\n", (int)o.TiledResourcesTier);
        printf("  conservative raster  : %d\n", (int)o.ConservativeRasterizationTier);
        printf("  resource heap tier   : %d\n", (int)o.ResourceHeapTier);
        printf("  double precision     : %d\n", (int)o.DoublePrecisionFloatShaderOps);
    }

    D3D12_FEATURE_DATA_ARCHITECTURE arch;
    memset(&arch, 0, sizeof arch);
    arch.NodeIndex = 0;
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_ARCHITECTURE,
                                                   &arch, sizeof arch)))
        printf("  UMA=%d cache-coherent-UMA=%d tile-based=%d\n",
               (int)arch.UMA, (int)arch.CacheCoherentUMA, (int)arch.TileBasedRenderer);

    /* A command queue is the cheapest object that forces the layer to touch the
     * underlying Vulkan queue it selected at device creation, so it catches
     * queue-family mapping mistakes that plain device creation would not. */
    D3D12_COMMAND_QUEUE_DESC qd;
    memset(&qd, 0, sizeof qd);
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue *q = NULL;
    hr = ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue,
                                         (void **)&q);
    if (SUCCEEDED(hr) && q) {
        printf("  direct command queue: created\n");
        ID3D12CommandQueue_Release(q);
    } else {
        printf("  CreateCommandQueue -> 0x%08lx\n", (unsigned long)hr);
        g_fail = 4;
    }

    ID3D12Device_Release(dev);
}

int main(int argc, char **argv)
{
    printf("d3dprobe -- headless DXVK / vkd3d-proton validation\n");
    int d3d12_only = argc == 2 && strcmp(argv[1], "--d3d12-only") == 0;
    if (!d3d12_only) {
        probe_dxgi();
        probe_d3d11();
    }
    probe_d3d12();
    printf("\n%s\n", g_fail ? "FAILURES PRESENT" : "OK");
    return g_fail;
}
