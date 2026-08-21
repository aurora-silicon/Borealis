/* Exercise the D3D11.4 fence path without creating a window or presenting.
 *
 * Triton's direct-scanout path uses exactly this protocol to ensure that the
 * producer has finished writing a primary before pfnPresentCb makes it live:
 * Context4::Signal, Flush, Fence::SetEventOnCompletion, wait.  Keeping the
 * probe independent of DXGI and DWM distinguishes a broken D3D11/Vulkan
 * timeline implementation from a display or flip-retirement failure.
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11_4.h>
#include <stdio.h>

static void print_hr(const char *what, HRESULT hr)
{
    printf("%s hr=0x%08lx\n", what, (unsigned long)hr);
}

int main(int argc, char **argv)
{
    const unsigned iterations = argc > 1 ? strtoul(argv[1], NULL, 10) : 32u;
    const DWORD timeout_ms = argc > 2 ? strtoul(argv[2], NULL, 10) : 5000u;
    const BOOL inner_dxvk = argc > 3 && strcmp(argv[3], "inner") == 0;
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0
    };
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    ID3D11Device5 *device5 = NULL;
    ID3D11DeviceContext4 *context4 = NULL;
    ID3D11Fence *fence = NULL;
    D3D_FEATURE_LEVEL level = 0;
    HANDLE event = NULL;
    HRESULT hr;
    unsigned completed = 0;
    HMODULE backend = NULL;
    typedef HRESULT (WINAPI *PFN_CREATE_DEVICE)(
        IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
        const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **,
        D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
    PFN_CREATE_DEVICE create_device = D3D11CreateDevice;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (inner_dxvk) {
        backend = LoadLibraryW(L"C:\\Windows\\System32\\dxvk_d3d11.dll");
        create_device = backend ? (PFN_CREATE_DEVICE)(void *)GetProcAddress(
            backend, "D3D11CreateDevice") : NULL;
        printf("inner backend=%p factory=%p error=%lu\n", (void *)backend,
               (void *)create_device, GetLastError());
        if (create_device == NULL)
            return 7;
    }
    hr = create_device(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                       levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                       &device, &level, &context);
    printf("D3D11CreateDevice path=%s hr=0x%08lx level=0x%x device=%p context=%p\n",
           inner_dxvk ? "inner-dxvk" : "system-triton", (unsigned long)hr,
           (unsigned)level, (void *)device, (void *)context);
    if (FAILED(hr))
        return 1;

    hr = ID3D11Device_QueryInterface(device, &IID_ID3D11Device5,
                                     (void **)&device5);
    print_hr("QueryInterface(ID3D11Device5)", hr);
    if (FAILED(hr))
        return 2;
    hr = ID3D11DeviceContext_QueryInterface(context,
                                             &IID_ID3D11DeviceContext4,
                                             (void **)&context4);
    print_hr("QueryInterface(ID3D11DeviceContext4)", hr);
    if (FAILED(hr))
        return 3;
    hr = ID3D11Device5_CreateFence(device5, 0, D3D11_FENCE_FLAG_NONE,
                                    &IID_ID3D11Fence, (void **)&fence);
    print_hr("CreateFence", hr);
    if (FAILED(hr))
        return 4;
    event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (event == NULL) {
        printf("CreateEvent error=%lu\n", GetLastError());
        return 5;
    }

    for (unsigned i = 1; i <= iterations; ++i) {
        const ULONGLONG start = GetTickCount64();
        UINT64 before = ID3D11Fence_GetCompletedValue(fence);
        HRESULT signal_hr = ID3D11DeviceContext4_Signal(context4, fence, i);
        ID3D11DeviceContext_Flush(context);
        HRESULT arm_hr = ID3D11Fence_SetEventOnCompletion(fence, i, event);
        DWORD wait_result = FAILED(arm_hr)
            ? WAIT_FAILED : WaitForSingleObject(event, timeout_ms);
        UINT64 after = ID3D11Fence_GetCompletedValue(fence);
        HRESULT removed = ID3D11Device_GetDeviceRemovedReason(device);

        printf("FENCE value=%u before=%llu signal=0x%08lx arm=0x%08lx "
               "wait=%lu after=%llu removed=0x%08lx elapsed_ms=%llu\n",
               i, (unsigned long long)before, (unsigned long)signal_hr,
               (unsigned long)arm_hr, (unsigned long)wait_result,
               (unsigned long long)after, (unsigned long)removed,
               (unsigned long long)(GetTickCount64() - start));
        if (FAILED(signal_hr) || FAILED(arm_hr) || wait_result != WAIT_OBJECT_0 ||
            after < i || FAILED(removed))
            break;
        completed = i;
    }

    printf("FENCE_PROBE %s completed=%u requested=%u final=%llu removed=0x%08lx\n",
           completed == iterations ? "PASS" : "FAIL", completed, iterations,
           (unsigned long long)ID3D11Fence_GetCompletedValue(fence),
           (unsigned long)ID3D11Device_GetDeviceRemovedReason(device));

    CloseHandle(event);
    ID3D11Fence_Release(fence);
    ID3D11DeviceContext4_Release(context4);
    ID3D11Device5_Release(device5);
    ID3D11DeviceContext_Release(context);
    ID3D11Device_Release(device);
    if (backend != NULL)
        FreeLibrary(backend);
    return completed == iterations ? 0 : 6;
}
