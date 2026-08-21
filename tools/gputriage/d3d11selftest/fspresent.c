/* Present full screen straight to the panel, with no DWM in the path.
 *
 * DWM is a bad first test for the flip path: it decides blt-vs-flip from
 * adapter caps before any driver code runs, and if it chooses blt there is
 * nothing left to observe. An ordinary app asking for an exclusive-fullscreen
 * flip-model swapchain exercises DxgkDdiSetVidPnSourceAddress* directly, so
 * FLIP_PRESENT/MPO counters moving proves the scanout path works independently
 * of whatever DWM decides. It also puts a colour on the panel a human can see.
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <stdio.h>

static const char *hrn(HRESULT hr)
{
    switch ((unsigned)hr) {
    case 0x00000000u: return "S_OK";
    case 0x80004005u: return "E_FAIL";
    case 0x80070057u: return "E_INVALIDARG";
    case 0x8007000Eu: return "E_OUTOFMEMORY";
    case 0x887A0001u: return "DXGI_ERROR_INVALID_CALL";
    case 0x887A0004u: return "DXGI_ERROR_UNSUPPORTED";
    case 0x887A0005u: return "DXGI_ERROR_DEVICE_REMOVED";
    case 0x887A0020u: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case 0x887A0022u: return "DXGI_ERROR_NOT_CURRENTLY_AVAILABLE";
    default: return "?";
    }
}

int main(int argc, char **argv)
{
    /* This process is killed by the harness after its run window, and stdio
     * FULL-buffers stdout when it is redirected to a file -- so every printf
     * below was being discarded on kill while unbuffered stderr survived.
     * That is why the swapchain/device results never appeared in the log and
     * only the ICD's stderr lines did.  Measured 2026-08-19. */
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    /* DPI awareness A/B. This driver publishes exactly ONE mode, the native
     * 3024x1964. A DPI-UNAWARE process sees a virtualised 1512x982 desktop and
     * asks DXGI to go exclusive at 1512x982 -- a mode we never advertise -- so
     * CommitVidPn hard-fails after dxgkrnl has already begun the transition and
     * the adapter is declared removed. Becoming DPI-aware makes
     * GetSystemMetrics report the true 3024x1964 and the request match the only
     * mode we publish. Set AURORA_DPI_AWARE=0 to reproduce the old behaviour. */
    {
        const char *dpi = getenv("AURORA_DPI_AWARE");
        if (dpi == NULL || dpi[0] != '0') {
            HMODULE u32 = GetModuleHandleA("user32.dll");
            typedef BOOL (WINAPI *PFN_SPDAC)(HANDLE);
            PFN_SPDAC set_ctx = u32 ? (PFN_SPDAC)(void *)GetProcAddress(
                u32, "SetProcessDpiAwarenessContext") : NULL;
            /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (HANDLE)-4 */
            BOOL ok = set_ctx ? set_ctx((HANDLE)(LONG_PTR)-4) : FALSE;
            printf("dpi_aware=%d (SetProcessDpiAwarenessContext %s)\n",
                   ok ? 1 : 0, set_ctx ? (ok ? "ok" : "failed") : "absent");
        } else {
            printf("dpi_aware=0 (disabled by AURORA_DPI_AWARE=0)\n");
        }
    }
    int seconds = (argc > 1) ? atoi(argv[1]) : 8;
    int exclusive = (argc > 2) ? atoi(argv[2]) : 1;
    /* argv[3]: 0 = flip model (default), 1 = legacy bitblt.  The old code only
     * tried blt as a FALLBACK when flip failed -- and flip SUCCEEDS on this
     * adapter, so blt was never once exercised. */
    const char *env_blt = getenv("AURORA_FORCE_BLT");
    int blt = (argc > 3) ? atoi(argv[3])
                         : ((env_blt != NULL && env_blt[0] == '1') ? 1 : 0);
    HRESULT hr;
    IDXGIFactory2 *factory = NULL;

    hr = CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&factory);
    printf("CreateDXGIFactory1 hr=0x%08lx %s\n", (unsigned long)hr, hrn(hr));
    if (FAILED(hr)) return 1;

    /* Name every adapter and output: "no device" and "no output" are different
     * failures and the caps we are testing live on a specific adapter. */
    for (UINT ai = 0;; ai++) {
        IDXGIAdapter1 *ad = NULL;
        if (IDXGIFactory2_EnumAdapters1(factory, ai, &ad) != S_OK) break;
        DXGI_ADAPTER_DESC1 d;
        IDXGIAdapter1_GetDesc1(ad, &d);
        printf("adapter[%u] vid=0x%04x did=0x%04x flags=0x%x vram=%lluMiB %ls\n",
               ai, d.VendorId, d.DeviceId, d.Flags,
               (unsigned long long)(d.DedicatedVideoMemory >> 20), d.Description);
        for (UINT oi = 0;; oi++) {
            IDXGIOutput *o = NULL;
            if (IDXGIAdapter1_EnumOutputs(ad, oi, &o) != S_OK) break;
            DXGI_OUTPUT_DESC od;
            IDXGIOutput_GetDesc(o, &od);
            printf("   output[%u] %ldx%ld attached=%d %ls\n", oi,
                   od.DesktopCoordinates.right - od.DesktopCoordinates.left,
                   od.DesktopCoordinates.bottom - od.DesktopCoordinates.top,
                   od.AttachedToDesktop, od.DeviceName);
            IDXGIOutput_Release(o);
        }
        IDXGIAdapter1_Release(ad);
    }

    static const D3D_FEATURE_LEVEL want[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = 0;
    IDXGIAdapter1 *use = NULL;
    IDXGIOutput *target_output = NULL;
    (void)IDXGIFactory2_EnumAdapters1(factory, 0, &use);
    /* Pin the OUTPUT we go exclusive on.  SetFullscreenState(.., NULL) lets
     * DXGI pick, and on this machine our panel enumerates as \\.\DISPLAY2
     * with a stale DISPLAY1 also present -- so NULL can hand the app to the
     * wrong output and the panel stays dark for reasons that look like a
     * driver bug. */
    if (use != NULL) {
        DXGI_OUTPUT_DESC od;
        if (IDXGIAdapter1_EnumOutputs(use, 0, &target_output) == S_OK &&
            target_output != NULL) {
            IDXGIOutput_GetDesc(target_output, &od);
            printf("target output %ls attached=%d\n",
                   od.DeviceName, od.AttachedToDesktop);
        } else {
            printf("target output: adapter0 has NO outputs\n");
        }
    }
    hr = D3D11CreateDevice((IDXGIAdapter *)use,
                           use ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                           NULL, 0, want, 2, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    printf("D3D11CreateDevice(adapter0) hr=0x%08lx %s fl=0x%x\n",
           (unsigned long)hr, hrn(hr), (unsigned)fl);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                               want, 2, D3D11_SDK_VERSION, &dev, &fl, &ctx);
        printf("D3D11CreateDevice(default) hr=0x%08lx %s fl=0x%x\n",
               (unsigned long)hr, hrn(hr), (unsigned)fl);
    }
    if (FAILED(hr)) return 2;

    WNDCLASSA wc = {0};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "AuroraFsPresent";
    RegisterClassA(&wc);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    HWND hwnd = CreateWindowExA(WS_EX_TOPMOST, "AuroraFsPresent", "AuroraFsPresent",
                                WS_POPUP, 0, 0, sw, sh, NULL, NULL, wc.hInstance, NULL);
    ShowWindow(hwnd, SW_SHOW);
    printf("window %dx%d mode=%s exclusive=%d\n", sw, sh,
           blt ? "BLT" : "FLIP", exclusive);

    DXGI_SWAP_CHAIN_DESC1 d = {0};
    d.Width = (UINT)sw; d.Height = (UINT)sh;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1 *sc = NULL;
    /* AURORA_FORCE_BLT=1 skips flip entirely and asks for the legacy bitblt
     * swap effect.  The fallback below only fires when FLIP fails, and FLIP
     * SUCCEEDS on this adapter -- so without this switch the blt path was
     * never exercised even once.  Measured 2026-08-19: a successful
     * FLIP_DISCARD swapchain presenting for 6 s moved ZERO driver counters,
     * because in flip model DWM owns the present to screen. */
    if (blt) {
        d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        d.BufferCount = 1;
        hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)dev, hwnd,
                                                  &d, NULL, NULL, &sc);
        printf("CreateSwapChainForHwnd DISCARD(blt, forced) hr=0x%08lx %s\n",
               (unsigned long)hr, hrn(hr));
    } else {
    hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)dev, hwnd,
                                              &d, NULL, NULL, &sc);
    printf("CreateSwapChainForHwnd FLIP_DISCARD hr=0x%08lx %s\n",
           (unsigned long)hr, hrn(hr));
    }
    if (FAILED(hr)) {
        d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD; d.BufferCount = 1;
        hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)dev, hwnd,
                                                  &d, NULL, NULL, &sc);
        printf("CreateSwapChainForHwnd DISCARD(blt) hr=0x%08lx %s\n",
               (unsigned long)hr, hrn(hr));
    }
    if (FAILED(hr)) return 3;

    if (exclusive) {
        hr = IDXGISwapChain1_SetFullscreenState(sc, TRUE,
                                                (IDXGIOutput *)target_output);
        printf("SetFullscreenState(TRUE, %s) hr=0x%08lx %s\n",
               target_output ? "pinned-output" : "NULL",
               (unsigned long)hr, hrn(hr));
    }

    ID3D11Texture2D *bb = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    hr = IDXGISwapChain1_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &rtv);
    printf("rtv hr=0x%08lx %s\n", (unsigned long)hr, hrn(hr));
    if (FAILED(hr)) return 4;

    /* argv[4] is a diagnostic exact-frame override. It lets the harness prove
     * whether the first N presents retire without changing the normal
     * seconds*60 stress contract. */
    int frames = (argc > 4) ? atoi(argv[4]) : seconds * 60, ok = 0;
    LARGE_INTEGER perf_frequency, present_begin, present_end;
    QueryPerformanceFrequency(&perf_frequency);
    QueryPerformanceCounter(&present_begin);
    for (int i = 0; i < frames; i++) {
        float c[4] = {(float)((i / 60) % 2), 0.15f, (float)(1 - (i / 60) % 2), 1.0f};
        if (i < 10)
            printf("frame[%d] ClearRenderTargetView begin\n", i);
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, c);
        if (i < 10)
            printf("frame[%d] ClearRenderTargetView end\n", i);
        if (i == 0) {
            const char *hold_text = getenv("AURORA_PREFLUSH_HOLD_MS");
            unsigned long hold_ms = hold_text ? strtoul(hold_text, NULL, 10) : 0;
            if (hold_ms != 0) {
                ID3D11DeviceContext_Flush(ctx);
                printf("first clear flushed; holding %lu ms before Present\n", hold_ms);
                Sleep(hold_ms);
            }
        }
        if (i < 10)
            printf("frame[%d] Present begin\n", i);
        HRESULT ph = IDXGISwapChain1_Present(sc, 1, 0);
        if (i < 10)
            printf("frame[%d] Present end hr=0x%08lx %s\n",
                   i, (unsigned long)ph, hrn(ph));
        if (FAILED(ph)) {
            printf("Present[%d] hr=0x%08lx %s\n", i, (unsigned long)ph, hrn(ph));
            break;
        }
        ok++;
        MSG m;
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
    }
    QueryPerformanceCounter(&present_end);
    {
        double elapsed = (double)(present_end.QuadPart - present_begin.QuadPart) /
                         (double)perf_frequency.QuadPart;
        double fps = elapsed > 0.0 ? (double)ok / elapsed : 0.0;
        printf("presents_ok=%d of %d elapsed_s=%.3f fps=%.3f\n",
               ok, frames, elapsed, fps);
    }
    if (exclusive) IDXGISwapChain1_SetFullscreenState(sc, FALSE, NULL);
    printf("done\n");
    return 0;
}
