/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * The DXVK attachment point.
 *
 * The vendored Triton DDI bridge converts D3D11 DDI calls back into D3D11 API
 * calls, so everything beneath it is an ordinary ID3D11Device.  It reaches that
 * device through exactly one extern -- npt_d3d11_create_device_internal, whose
 * signature is D3D11CreateDevice's -- which is why this file is the whole of
 * the backend attachment.
 *
 * TWO TRAPS, both specific to being a UMD rather than an application.
 *
 * 1. WE MUST NOT LOAD "d3d11.dll".
 *    This driver is loaded BY the system d3d11.dll.  Resolving that name again
 *    returns the module already in the process -- the runtime that is calling
 *    us -- and D3D11CreateDevice would re-enter the runtime, which would select
 *    this UMD, which would call the factory again.  Unbounded recursion inside
 *    the application's process on its first device create.
 *
 *    So DXVK must be built under a DIFFERENT file name, and we load that.
 *    MEASURED in DXVK 3.0.2: `dxvk_name_prefix` is set to 'dxvk_' only on the
 *    non-Windows branch (meson.build:168) and to '' on the Windows branch
 *    (:128), so a stock Windows build produces d3d11.dll and dxgi.dll -- names
 *    that collide with the very runtime loading us.  It also links
 *    `lib_dxgi = cpp.find_library('dxgi')` (:108, used at
 *    src/d3d11/meson.build:73), so DXVK's d3d11 imports plain "dxgi.dll" by
 *    name and would bind to the SYSTEM dxgi rather than its own -- which
 *    enumerates dxgkrnl adapters instead of Vulkan devices.  The non-Windows
 *    branch already does the right thing (`d3d11_dxgi_deps = [ dxgi_dep ]`,
 *    :77), so the fix is to take that branch on Windows too and give the
 *    prefix a value.  See umd/README.md §11.
 *
 *    Worth stating plainly because it qualifies a claim we have been repeating:
 *    "DXVK cross-builds for aarch64 with zero patches" is true for an
 *    app-local deployment and NOT true for use inside a UMD.  Build-verified is
 *    not deployment-verified.
 *
 * 2. WE MUST LOAD FROM BESIDE OURSELVES, BY ABSOLUTE PATH.
 *    A UMD is loaded out of the driver store; the application's directory and
 *    current directory are arbitrary and attacker-influenced.  A bare
 *    LoadLibrary would search those first, so a file named like our backend
 *    dropped next to any D3D application would be loaded into every process
 *    that uses the GPU.  We resolve our own module's directory and load the
 *    absolute path with LOAD_WITH_ALTERED_SEARCH_PATH so the backend's own
 *    dependencies resolve beside it too.
 */

#include <windows.h>
#include <d3d11.h>

#include "triton_log.h"

/* Built by gpu/dxvk-port with a name prefix so it cannot collide with the
 * system runtime.  Kept as a macro so the packaging and the loader agree by
 * construction rather than by convention. */
#ifndef AURORA_DXVK_D3D11_DLL
/* This is the exact output name enforced by
 * gpu/dxvk-port/patches/0001-umd-safe-module-names.patch and audited by its
 * build script.  Keeping a hypothetical AuroraDxvk* name here made a valid
 * renamed backend artifact undiscoverable at runtime. */
#define AURORA_DXVK_D3D11_DLL "dxvk_d3d11.dll"
#endif

typedef HRESULT(WINAPI *PFN_AURORA_D3D11_CREATE_DEVICE)(
    IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL *, UINT, UINT,
    ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);

static INIT_ONCE                     g_backendOnce = INIT_ONCE_STATIC_INIT;
static PFN_AURORA_D3D11_CREATE_DEVICE g_pfnCreateDevice;

/* Absolute path to `leaf` in the directory this module was loaded from. */
static BOOL
AuroraPathBesideSelf(const char *leaf, char *out, DWORD cch)
{
    HMODULE self = NULL;
    DWORD   n;
    char   *slash;

    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(void *)&AuroraPathBesideSelf, &self))
        return FALSE;

    n = GetModuleFileNameA(self, out, cch);
    if (n == 0 || n >= cch)
        return FALSE;

    slash = strrchr(out, '\\');
    if (slash == NULL)
        return FALSE;
    slash[1] = '\0';

    if (strlen(out) + strlen(leaf) + 1 > cch)
        return FALSE;
    strcat(out, leaf);
    return TRUE;
}

static BOOL CALLBACK
AuroraLoadBackendOnce(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    char    path[MAX_PATH * 2];
    HMODULE backend;

    (void)once; (void)param; (void)ctx;

    if (!AuroraPathBesideSelf(AURORA_DXVK_D3D11_DLL, path, sizeof path)) {
        TR_LOG("backend: cannot resolve a path beside this module");
        return TRUE;      /* leave g_pfnCreateDevice NULL; CreateDevice fails */
    }

    /* Absolute path + ALTERED_SEARCH_PATH: never the application directory,
     * and the backend's own dependencies resolve beside the backend. */
    backend = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (backend == NULL) {
        TR_LOG("backend: LoadLibraryEx(%s) failed %lu", path, GetLastError());
        return TRUE;
    }

    g_pfnCreateDevice = (PFN_AURORA_D3D11_CREATE_DEVICE)(void *)
        GetProcAddress(backend, "D3D11CreateDevice");
    if (g_pfnCreateDevice == NULL) {
        TR_LOG("backend: %s exports no D3D11CreateDevice", AURORA_DXVK_D3D11_DLL);
        FreeLibrary(backend);
        return TRUE;
    }

    /* Deliberately not FreeLibrary'd on success: the returned device outlives
     * this call and the module must stay resident for the process lifetime. */
    TR_LOG("backend: loaded %s", path);
    return TRUE;
}

HRESULT
npt_d3d11_create_device_internal(IDXGIAdapter *pAdapter,
                                 D3D_DRIVER_TYPE DriverType,
                                 HMODULE Software,
                                 UINT Flags,
                                 const D3D_FEATURE_LEVEL *pFeatureLevels,
                                 UINT FeatureLevels,
                                 UINT SDKVersion,
                                 ID3D11Device **ppDevice,
                                 D3D_FEATURE_LEVEL *pFeatureLevel,
                                 ID3D11DeviceContext **ppImmediateContext)
{
    InitOnceExecuteOnce(&g_backendOnce, AuroraLoadBackendOnce, NULL, NULL);

    if (g_pfnCreateDevice == NULL)
        return DXGI_ERROR_UNSUPPORTED;

    return g_pfnCreateDevice(pAdapter, DriverType, Software, Flags,
                             pFeatureLevels, FeatureLevels, SDKVersion,
                             ppDevice, pFeatureLevel, ppImmediateContext);
}
