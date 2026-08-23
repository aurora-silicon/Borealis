/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Milestone 0 harness: does a D3D10-DDI-only UMD hold up its end, and will the
 * system D3D11 runtime accept one?
 *
 * The whole D3D10-first roadmap rests on one unverified assumption -- that
 * Windows 11 ARM64's d3d11.dll still negotiates down to the D3D10 DDI.  This
 * probe is built to answer that offline, and it is deliberately split into two
 * stages with very different dependencies:
 *
 *   STAGE A -- driver-side contract.  Loads the UMD directly, calls
 *     OpenAdapter10_2 / pfnGetSupportedVersions / pfnCalcPrivateDeviceSize /
 *     pfnCreateDevice by hand, and checks the returned tables.  It imports
 *     nothing but kernel32, so it runs ANYWHERE an ARM64 PE runs -- including
 *     the WinPE image this project already boots in QEMU for signing, which
 *     MEASURED has dxgkrnl.sys but no d3d11.dll, no dxgi.dll and no d3d10*.dll
 *     (windows-iso/sources/boot.wim, both images, build 26100).
 *
 *   STAGE B -- runtime acceptance.  D3D11CreateDevice(D3D_DRIVER_TYPE_SOFTWARE,
 *     hUmd, ...) at feature level 10_0.  This is the same call Mesa's own
 *     d3d10umd test makes against its own D3D10.0-only UMD
 *     (src/gallium/targets/d3d10umd/tests/tri.cpp:99, :120-131), so it is a
 *     maintained upstream configuration -- on x86.  d3d11.dll is resolved
 *     lazily so that its absence is a clean SKIP rather than a load failure.
 *
 * Stage B answers the real question. Stage A exists because it is runnable
 * today with what this project already has, and because a Stage B failure is
 * only interpretable if Stage A passed first.
 *
 * NOTE the seam Stage B does NOT cross: D3D_DRIVER_TYPE_SOFTWARE bypasses
 * dxgkrnl entirely (which is why Mesa's target ships its own D3DKMT*).  It
 * proves the runtime's DDI-version negotiation, not adapter binding through
 * UserModeDriverName.  That last step needs a throwaway machine and is
 * Milestone 0's second half.
 */

#include "aurora_ddi.h"

#include <stdio.h>

static int g_failures;

static void
report(const char *stage, int ok, const char *what)
{
    printf("%-8s %-5s %s\n", stage, ok ? "OK" : "FAIL", what);
    if (!ok)
        ++g_failures;
}

/* ------------------------------------------------------------------------
 * Runtime-side callbacks.
 *
 * The UMD copies these at CreateDevice and calls pfnSetErrorCb from every
 * trap.  Counting the calls is how the probe distinguishes "the driver
 * refused honestly" from "the driver did nothing".
 * --------------------------------------------------------------------- */

static UINT    g_errorCbCalls;
static HRESULT g_lastError;

static VOID APIENTRY
ProbeSetErrorCb(D3D10DDI_HRTCORELAYER hRTCoreLayer, HRESULT hr)
{
    (void)hRTCoreLayer;
    ++g_errorCbCalls;
    g_lastError = hr;
}

/* ------------------------------------------------------------------------
 * Stage A
 * --------------------------------------------------------------------- */

static int
StageA(HMODULE hUmd)
{
    PFND3D10DDI_OPENADAPTER pfnOpenAdapter10_2;
    PFND3D10DDI_OPENADAPTER pfnOpenAdapter10;
    D3D10DDIARG_OPENADAPTER openData;
    D3D10_2DDI_ADAPTERFUNCS adapterFuncs;
    D3DDDI_ADAPTERCALLBACKS adapterCallbacks;
    UINT64 versions[16];
    UINT32 count = 0;
    HRESULT hr;
    UINT i;
    UINT32 chosenInterface = 0;
    SIZE_T privateSize;

    pfnOpenAdapter10_2 = (PFND3D10DDI_OPENADAPTER)(void *)
        GetProcAddress(hUmd, "OpenAdapter10_2");
    pfnOpenAdapter10 = (PFND3D10DDI_OPENADAPTER)(void *)
        GetProcAddress(hUmd, "OpenAdapter10");

    report("A", pfnOpenAdapter10_2 != NULL, "OpenAdapter10_2 is exported");
    report("A", pfnOpenAdapter10 != NULL, "OpenAdapter10 is exported");
    if (pfnOpenAdapter10_2 == NULL)
        return 0;

    ZeroMemory(&openData, sizeof openData);
    ZeroMemory(&adapterFuncs, sizeof adapterFuncs);
    ZeroMemory(&adapterCallbacks, sizeof adapterCallbacks);
    openData.pAdapterFuncs_2   = &adapterFuncs;
    openData.pAdapterCallbacks = &adapterCallbacks;
    /* Documented to be ignored on the _2 entry point; set to a value the
     * driver must NOT be keying off. */
    openData.Interface = 0xdeadbeefu;

    hr = pfnOpenAdapter10_2(&openData);
    report("A", SUCCEEDED(hr), "OpenAdapter10_2 succeeds");
    if (FAILED(hr))
        return 0;

    report("A", openData.hAdapter.pDrvPrivate != NULL,
           "OpenAdapter10_2 returns a driver adapter handle");
    report("A", adapterFuncs.pfnCalcPrivateDeviceSize != NULL &&
                adapterFuncs.pfnCreateDevice != NULL &&
                adapterFuncs.pfnCloseAdapter != NULL,
           "adapter function table is fully populated");
    report("A", adapterFuncs.pfnGetSupportedVersions != NULL &&
                adapterFuncs.pfnGetCaps != NULL,
           "the _2 adapter entries are populated");

    /* Two-call protocol: count first, then the buffer. */
    hr = adapterFuncs.pfnGetSupportedVersions(openData.hAdapter, &count, NULL);
    report("A", SUCCEEDED(hr) && count > 0,
           "pfnGetSupportedVersions reports a count");
    if (FAILED(hr) || count == 0 || count > ARRAYSIZE(versions))
        return 0;

    ZeroMemory(versions, sizeof versions);
    hr = adapterFuncs.pfnGetSupportedVersions(openData.hAdapter, &count,
                                              versions);
    report("A", SUCCEEDED(hr), "pfnGetSupportedVersions fills the buffer");
    if (FAILED(hr))
        return 0;

    printf("         .... driver advertises %u DDI interface version(s):\n",
           (unsigned)count);
    for (i = 0; i < count; ++i) {
        UINT32 iface = aurora_umd_ddi_supported_iface(versions[i]);
        UINT32 build = aurora_umd_ddi_supported_build(versions[i]);

        printf("         ....   0x%08lx (major %u minor %u) build %u\n",
               (unsigned long)iface, (unsigned)(iface >> 16),
               (unsigned)(iface & 0xffffu), (unsigned)build);
        if (i == 0)
            chosenInterface = iface;
    }

    /* Create a device on the newest advertised interface, exactly as the
     * runtime would. */
    {
        D3D10DDIARG_CALCPRIVATEDEVICESIZE calcArgs;

        ZeroMemory(&calcArgs, sizeof calcArgs);
        calcArgs.Interface = chosenInterface;
        privateSize = adapterFuncs.pfnCalcPrivateDeviceSize(openData.hAdapter,
                                                            &calcArgs);
    }
    report("A", privateSize > 0, "pfnCalcPrivateDeviceSize returns non-zero");
    if (privateSize == 0)
        return 0;

    {
        D3D10DDIARG_CREATEDEVICE createData;
        D3D10DDI_DEVICEFUNCS deviceFuncs10;
        D3D11DDI_DEVICEFUNCS deviceFuncs11;
        D3D10DDI_CORELAYER_DEVICECALLBACKS umCallbacks;
        D3DDDI_DEVICECALLBACKS ktCallbacks;
        DXGI_DDI_BASE_FUNCTIONS dxgiFuncs;
        DXGI_DDI_BASE_CALLBACKS dxgiCallbacks;
        void *pPrivate;
        void **slots;
        SIZE_T slotCount;
        SIZE_T nullSlots = 0;
        SIZE_T s;
        int isD3D11 =
            aurora_umd_ddi_devicefuncs_kind(chosenInterface) ==
            AURORA_UMD_DEVICEFUNCS_D3D11;

        pPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, privateSize);
        if (pPrivate == NULL) {
            report("A", 0, "allocate driver-private device storage");
            return 0;
        }

        /* Poison the tables so a slot the driver forgets shows up as a
         * recognisable value rather than as an accidental zero. */
        FillMemory(&deviceFuncs10, sizeof deviceFuncs10, 0xcd);
        FillMemory(&deviceFuncs11, sizeof deviceFuncs11, 0xcd);
        ZeroMemory(&umCallbacks, sizeof umCallbacks);
        ZeroMemory(&ktCallbacks, sizeof ktCallbacks);
        ZeroMemory(&dxgiFuncs, sizeof dxgiFuncs);
        ZeroMemory(&dxgiCallbacks, sizeof dxgiCallbacks);
        umCallbacks.pfnSetErrorCb = ProbeSetErrorCb;

        ZeroMemory(&createData, sizeof createData);
        createData.Interface    = chosenInterface;
        createData.pKTCallbacks = &ktCallbacks;
        createData.pUMCallbacks = &umCallbacks;
        createData.hDrvDevice.pDrvPrivate = pPrivate;
        createData.DXGIBaseDDI.pDXGIBaseCallbacks     = &dxgiCallbacks;
        createData.DXGIBaseDDI.pDXGIDDIBaseFunctions  = &dxgiFuncs;
        /* Deliberately the 7-entry base table: a D3D10.0 device must not
         * have the 8th slot written, and this is what catches it. */
        if (isD3D11)
            createData.p11DeviceFuncs = &deviceFuncs11;
        else
            createData.pDeviceFuncs = &deviceFuncs10;

        hr = adapterFuncs.pfnCreateDevice(openData.hAdapter, &createData);
        report("A", SUCCEEDED(hr), "pfnCreateDevice succeeds");

        if (SUCCEEDED(hr)) {
            if (isD3D11) {
                slots = (void **)&deviceFuncs11;
                slotCount = sizeof deviceFuncs11 / sizeof(void *);
            } else {
                slots = (void **)&deviceFuncs10;
                slotCount = sizeof deviceFuncs10 / sizeof(void *);
            }

            /* Every slot must be a real address.  A NULL slot is a null call
             * inside the application; a 0xcdcd... slot means the driver never
             * wrote it at all. */
            for (s = 0; s < slotCount; ++s) {
                if (slots[s] == NULL ||
                    slots[s] == (void *)(ULONG_PTR)0xcdcdcdcdcdcdcdcdull)
                    ++nullSlots;
            }
            printf("         .... device table is %llu slots\n",
                   (unsigned long long)slotCount);
            report("A", nullSlots == 0,
                   "every device-function slot was written by the driver");

            /* The DXGI table is separate storage and must also be filled. */
            report("A", dxgiFuncs.pfnPresent != NULL &&
                        dxgiFuncs.pfnBlt != NULL,
                   "DXGI DDI base functions were written");

            /* An implemented, backend-free entry must actually work. */
            {
                UINT caps = 0xffffffffu;
                D3D10DDI_HDEVICE hDevice;

                hDevice.pDrvPrivate = pPrivate;
                if (isD3D11)
                    deviceFuncs11.pfnCheckFormatSupport(
                        hDevice, DXGI_FORMAT_R8G8B8A8_UNORM, &caps);
                else
                    deviceFuncs10.pfnCheckFormatSupport(
                        hDevice, DXGI_FORMAT_R8G8B8A8_UNORM, &caps);
                report("A", caps != 0xffffffffu && caps != 0,
                       "pfnCheckFormatSupport reports caps for RGBA8");

                caps = 0xffffffffu;
                if (isD3D11)
                    deviceFuncs11.pfnCheckFormatSupport(
                        hDevice, (DXGI_FORMAT)0x7fffffff, &caps);
                else
                    deviceFuncs10.pfnCheckFormatSupport(
                        hDevice, (DXGI_FORMAT)0x7fffffff, &caps);
                report("A", caps == 0,
                       "pfnCheckFormatSupport fails closed on a bogus format");

                /* And an unimplemented entry must refuse loudly, not
                 * silently.  This is the property that keeps a half-built
                 * driver debuggable. */
                g_errorCbCalls = 0;
                g_lastError = S_OK;
                if (isD3D11)
                    deviceFuncs11.pfnDraw(hDevice, 3, 0);
                else
                    deviceFuncs10.pfnDraw(hDevice, 3, 0);
                report("A", g_errorCbCalls == 1 && g_lastError == E_NOTIMPL,
                       "an unimplemented entry reports E_NOTIMPL via "
                       "pfnSetErrorCb");

                if (isD3D11)
                    deviceFuncs11.pfnDestroyDevice(hDevice);
                else
                    deviceFuncs10.pfnDestroyDevice(hDevice);
            }
        }

        HeapFree(GetProcessHeap(), 0, pPrivate);
    }

    hr = adapterFuncs.pfnCloseAdapter(openData.hAdapter);
    report("A", SUCCEEDED(hr), "pfnCloseAdapter succeeds");
    return 1;
}

/* ------------------------------------------------------------------------
 * Stage ENV -- what does dxgkrnl's adapter world look like here?
 *
 * Diagnostic, never pass/fail: it exists because Stage B failed E_UNEXPECTED
 * in the WinPE VM while the diag DLL's trace proved the runtime never called
 * into the software module at all -- so the failure is upstream of the UMD,
 * in the runtime's own early path.  The modern SOFTWARE/WARP path still
 * stands up a dxgkrnl device (BasicRender is the software adapter), so the
 * first question about any environment is which KMT adapters it can
 * enumerate.  gdi32 is resolved lazily for the same reason d3d11 is.
 * --------------------------------------------------------------------- */

typedef LONG PROBE_NTSTATUS;

typedef struct PROBE_KMT_ADAPTERINFO {
    UINT32 hAdapter;
    LUID   AdapterLuid;
    ULONG  NumOfSources;
    BOOL   bPrecisePresentRegionsPreferred;
} PROBE_KMT_ADAPTERINFO;

typedef struct PROBE_KMT_ENUMADAPTERS2 {
    ULONG                  NumAdapters;
    PROBE_KMT_ADAPTERINFO *pAdapters;
} PROBE_KMT_ENUMADAPTERS2;

typedef PROBE_NTSTATUS(APIENTRY *PFN_KMT_ENUMADAPTERS2)(
    PROBE_KMT_ENUMADAPTERS2 *);

static void
StageEnv(void)
{
    HMODULE hGdi32;
    PFN_KMT_ENUMADAPTERS2 pfnEnum;
    PROBE_KMT_ENUMADAPTERS2 args;
    PROBE_KMT_ADAPTERINFO adapters[16];
    PROBE_NTSTATUS st;
    ULONG i;

    hGdi32 = LoadLibraryA("gdi32.dll");
    if (hGdi32 == NULL) {
        printf("ENV      .... no gdi32.dll; no D3DKMT surface at all\n");
        return;
    }
    pfnEnum = (PFN_KMT_ENUMADAPTERS2)(void *)
        GetProcAddress(hGdi32, "D3DKMTEnumAdapters2");
    if (pfnEnum == NULL) {
        printf("ENV      .... gdi32.dll exports no D3DKMTEnumAdapters2\n");
        return;
    }

    ZeroMemory(&args, sizeof args);
    st = pfnEnum(&args);            /* count query: pAdapters == NULL */
    if (st < 0) {
        printf("ENV      .... D3DKMTEnumAdapters2(count) -> 0x%08lx\n",
               (unsigned long)st);
        return;
    }
    printf("ENV      .... dxgkrnl enumerates %lu adapter(s)\n",
           (unsigned long)args.NumAdapters);

    if (args.NumAdapters == 0 || args.NumAdapters > ARRAYSIZE(adapters))
        return;
    ZeroMemory(adapters, sizeof adapters);
    args.pAdapters = adapters;
    st = pfnEnum(&args);
    if (st < 0) {
        printf("ENV      .... D3DKMTEnumAdapters2(fill) -> 0x%08lx\n",
               (unsigned long)st);
        return;
    }
    for (i = 0; i < args.NumAdapters; ++i) {
        printf("ENV      ....   adapter %lu: luid %08lx:%08lx sources %lu\n",
               (unsigned long)i,
               (unsigned long)adapters[i].AdapterLuid.HighPart,
               (unsigned long)adapters[i].AdapterLuid.LowPart,
               (unsigned long)adapters[i].NumOfSources);
    }
}

/* ------------------------------------------------------------------------
 * Stage B -- resolved lazily so a machine without the D3D runtime SKIPs.
 * --------------------------------------------------------------------- */

typedef HRESULT(WINAPI *PFN_D3D11_CREATE_DEVICE)(
    void *pAdapter, UINT DriverType, HMODULE Software, UINT Flags,
    const UINT *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
    void **ppDevice, UINT *pFeatureLevel, void **ppImmediateContext);

/* MEASURED, SDK 26100.6584 um/d3dcommon.h:85-90: UNKNOWN=0, HARDWARE=1,
 * REFERENCE=2, NULL=3, SOFTWARE=4, WARP=5.  The first WinPE execution of this
 * probe (2026-08-06) had 5 here -- WARP -- and a non-NULL Software module with
 * DriverType != SOFTWARE is exactly the documented E_INVALIDARG, so Stage B
 * failed before the negotiation question was ever asked.  The mirrored
 * constant is now pinned to the header value it mirrors. */
#define PROBE_DRIVER_TYPE_SOFTWARE 4u   /* D3D_DRIVER_TYPE_SOFTWARE */
#define PROBE_FEATURE_LEVEL_10_0   0xa000u
#define PROBE_D3D11_SDK_VERSION    7u

static void
StageB(HMODULE hUmd)
{
    HMODULE hD3D11;
    PFN_D3D11_CREATE_DEVICE pfnCreate;
    const UINT levels[] = { PROBE_FEATURE_LEVEL_10_0 };
    void *pDevice = NULL;
    void *pContext = NULL;
    UINT achieved = 0;
    HRESULT hr;

    hD3D11 = LoadLibraryA("d3d11.dll");
    if (hD3D11 == NULL) {
        printf("B        SKIP  d3d11.dll is not present on this system\n");
        printf("         .... Stage B needs a Windows image that ships the D3D\n");
        printf("         .... user-mode runtime; WinPE does not.\n");
        return;
    }

    pfnCreate = (PFN_D3D11_CREATE_DEVICE)(void *)
        GetProcAddress(hD3D11, "D3D11CreateDevice");
    if (pfnCreate == NULL) {
        report("B", 0, "d3d11.dll exports D3D11CreateDevice");
        return;
    }

    /* THE question: given a UMD that advertises only the D3D10 DDI, does the
     * D3D11 runtime negotiate down and create a feature-level-10_0 device? */
    hr = pfnCreate(NULL, PROBE_DRIVER_TYPE_SOFTWARE, hUmd, 0,
                   levels, (UINT)ARRAYSIZE(levels), PROBE_D3D11_SDK_VERSION,
                   &pDevice, &achieved, &pContext);

    printf("B        .... D3D11CreateDevice(SOFTWARE) -> hr=0x%08lx "
           "featureLevel=0x%04x\n",
           (unsigned long)hr, (unsigned)achieved);
    report("B", SUCCEEDED(hr),
           "the D3D11 runtime creates a device on a D3D10-DDI-only UMD");

    if (SUCCEEDED(hr)) {
        report("B", achieved == PROBE_FEATURE_LEVEL_10_0,
               "the runtime reports feature level 10_0");
    }
}

int
main(int argc, char **argv)
{
    const char *umdPath = (argc > 1) ? argv[1] : "AuroraD3D11.dll";
    HMODULE hUmd;

    printf("aurora-ddiprobe: Milestone 0 -- D3D10-DDI acceptance\n");
    printf("UMD under test: %s\n\n", umdPath);

    hUmd = LoadLibraryA(umdPath);
    if (hUmd == NULL) {
        printf("A        FAIL  LoadLibrary(%s) -> %lu\n", umdPath,
               (unsigned long)GetLastError());
        return 2;
    }

    if (!StageA(hUmd))
        printf("A        .... stage A stopped early; stage B is not "
               "interpretable\n");
    printf("\n");
    StageEnv();
    printf("\n");
    StageB(hUmd);

    printf("\n%s (%d failure(s))\n",
           g_failures == 0 ? "AURORA_DDIPROBE_PASS" : "AURORA_DDIPROBE_FAIL",
           g_failures);
    return g_failures == 0 ? 0 : 1;
}
