/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * D3DKMT call-sequence recorder for the Milestone 0 SOFTWARE-path probe.
 *
 * WHY THIS EXISTS.  Stage B (D3D11CreateDevice(D3D_DRIVER_TYPE_SOFTWARE))
 * against Microsoft's ARM64 d3d11.dll (build 26200) fails with E_UNEXPECTED
 * after parameter validation.  The working hypothesis, corroborated two ways,
 * is that the SOFTWARE path resolves the D3DKMT surface from the *software
 * driver's own module* rather than from gdi32/dxgkrnl:
 *
 *   - Mesa's d3d10umd target exports ~45 D3DKMT* functions from the UMD DLL
 *     (src/gallium/targets/d3d10umd/d3d10.def.in) and ships a software
 *     implementation (D3DKMT.cpp, 725 lines) for exactly this configuration.
 *   - MEASURED: the ARM64 d3d11.dll carries 37 unique ASCII `D3DKMT*` name
 *     strings -- GetProcAddress names, since its D3DKMT *imports* come from
 *     gdi32 via the import table.
 *
 * This TU is linked ONLY into AuroraD3D11_diag.dll, a probe asset that is
 * never packaged.  Every export appends its name to `kmt-diag.log` beside the
 * DLL and fails with STATUS_UNSUCCESSFUL, so one probe run converts
 * E_UNEXPECTED into the exact ordered list of KMT calls the runtime makes.
 * That list -- not Mesa's export list -- is then the specification for a real
 * software KMT layer, implemented call by call rather than guessed.
 *
 * The shipping AuroraD3D11.dll is unaffected: its export surface remains
 * exactly OpenAdapter10 / OpenAdapter10_2 (audited by build-macos.sh).
 */

#include <windows.h>

typedef LONG AURORA_NTSTATUS;               /* d3dkmthk NTSTATUS, sans WDK */
#define AURORA_STATUS_UNSUCCESSFUL     ((AURORA_NTSTATUS)0xC0000001L)
#define AURORA_STATUS_NOT_IMPLEMENTED  ((AURORA_NTSTATUS)0xC0000002L)
#define AURORA_STATUS_INVALID_PARAMETER ((AURORA_NTSTATUS)0xC000000DL)

static CRITICAL_SECTION g_logLock;
static BOOL             g_logLockInit;

/* Resolve "kmt-diag.log" beside this module; the probe media is writable. */
static BOOL
DiagLogPath(char *out, DWORD cch)
{
    HMODULE self = NULL;
    DWORD   n;
    char   *slash;

    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(void *)&DiagLogPath, &self))
        return FALSE;
    n = GetModuleFileNameA(self, out, cch);
    if (n == 0 || n >= cch)
        return FALSE;
    slash = strrchr(out, '\\');
    if (slash == NULL)
        return FALSE;
    slash[1] = '\0';
    if (strlen(out) + sizeof "kmt-diag.log" > cch)
        return FALSE;
    strcat(out, "kmt-diag.log");
    return TRUE;
}

static void
DiagRecord(const char *name)
{
    char   path[MAX_PATH * 2];
    HANDLE h;
    DWORD  written;

    if (!g_logLockInit) {
        /* Benign race: worst case two threads both initialise; the probe is
         * single-threaded through device creation anyway. */
        InitializeCriticalSection(&g_logLock);
        g_logLockInit = TRUE;
    }
    if (!DiagLogPath(path, sizeof path))
        return;

    EnterCriticalSection(&g_logLock);
    h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL,
                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        WriteFile(h, name, (DWORD)strlen(name), &written, NULL);
        WriteFile(h, "\r\n", 2, &written, NULL);
        CloseHandle(h);
    }
    LeaveCriticalSection(&g_logLock);
}

/* The DDI-side trace hook (AURORA_UMD_DIAG_TRACE in aurora_ddi.h): the diag
 * build compiles the adapter/device TUs with -DAURORA_UMD_DIAG so the entry
 * points the runtime reaches are recorded alongside any KMT calls, in call
 * order.  The first Stage B run produced NO kmt-diag.log at all, so the next
 * question is whether OpenAdapter10_2 is reached before the failure. */
void
AuroraUmdDiagRecord(const char *what, unsigned long value)
{
    /* Manual hex formatting: keeps the diag DLL's import set identical to the
     * shipping DLL's (kernel32 + UCRT), rather than growing user32 for
     * wsprintfA. */
    char   line[128];
    size_t n = 0;
    int    shift;

    while (what[n] != '\0' && n < sizeof line - 12)
        line[n] = what[n], ++n;
    line[n++] = ' ';
    line[n++] = '0';
    line[n++] = 'x';
    for (shift = 28; shift >= 0; shift -= 4)
        line[n++] = "0123456789abcdef"[(value >> shift) & 0xf];
    line[n] = '\0';
    DiagRecord(line);
}

/* Every D3DKMT* entry point takes one pointer argument on this ABI; the stub
 * never dereferences it, so one shape serves all 37.  The list is exactly the
 * `D3DKMT[A-Za-z]+` ASCII strings MEASURED in the ARM64 d3d11.dll
 * (Win11 25H2, build 26200, sha256 dc97801d...), not a header inventory. */
#define AURORA_KMT_DIAG_STUB(name)                                            \
    __declspec(dllexport) AURORA_NTSTATUS APIENTRY name(void *pArg)           \
    {                                                                         \
        (void)pArg;                                                           \
        DiagRecord(#name);                                                    \
        return AURORA_STATUS_UNSUCCESSFUL;                                    \
    }

AURORA_KMT_DIAG_STUB(D3DKMTCreateAllocation)
AURORA_KMT_DIAG_STUB(D3DKMTCreateContext)
AURORA_KMT_DIAG_STUB(D3DKMTCreateDCFromMemory)
AURORA_KMT_DIAG_STUB(D3DKMTCreateSynchronizationObject)
AURORA_KMT_DIAG_STUB(D3DKMTDestroyAllocation)
AURORA_KMT_DIAG_STUB(D3DKMTDestroyContext)
AURORA_KMT_DIAG_STUB(D3DKMTDestroyDCFromMemory)
AURORA_KMT_DIAG_STUB(D3DKMTDestroySynchronizationObject)
AURORA_KMT_DIAG_STUB(D3DKMTEscape)

/* QueryAdapterInfo gets a shaped stub: the 26200 SOFTWARE path calls it
 * repeatedly (11 calls MEASURED before E_UNEXPECTED), and *which* KMTQAITYPE
 * values it asks for is the specification for the software KMT layer.  The
 * struct layout is d3dkmthk.h D3DKMT_QUERYADAPTERINFO: hAdapter (UINT),
 * Type (UINT), pPrivateDriverData (PVOID), PrivateDriverDataSize (UINT). */
typedef struct AURORA_KMT_QUERYADAPTERINFO {
    UINT32 hAdapter;
    UINT32 Type;
    void  *pPrivateDriverData;
    UINT32 PrivateDriverDataSize;
} AURORA_KMT_QUERYADAPTERINFO;

/* MEASURED (this VM, 26200 runtime): the SOFTWARE path's entire question is
 * Type 1 = KMTQAITYPE_UMDRIVERNAME with DataSize 0x20c, which is exactly
 * sizeof(D3DKMT_UMDFILENAMEINFO): KMTUMDVERSION Version (4) + pad? none --
 * 4 + 260*2 = 524 = 0x20c.  It retried it 11 times against a failing stub and
 * then E_UNEXPECTED'd.  So the software module is asked to name its own UMD
 * file; the answer is this module's path. */
typedef struct AURORA_KMT_UMDFILENAMEINFO {
    UINT32 Version;                     /* KMTUMDVERSION, in */
    WCHAR  UmdFileName[260];            /* out */
} AURORA_KMT_UMDFILENAMEINFO;

__declspec(dllexport) AURORA_NTSTATUS APIENTRY
D3DKMTQueryAdapterInfo(AURORA_KMT_QUERYADAPTERINFO *pArg)
{
    if (pArg == NULL) {
        DiagRecord("D3DKMTQueryAdapterInfo (NULL arg)");
        return AURORA_STATUS_UNSUCCESSFUL;
    }

    AuroraUmdDiagRecord("D3DKMTQueryAdapterInfo.Type", pArg->Type);
    AuroraUmdDiagRecord("  .hAdapter", pArg->hAdapter);
    AuroraUmdDiagRecord("  .DataSize", pArg->PrivateDriverDataSize);

    if (pArg->Type == 1 /* KMTQAITYPE_UMDRIVERNAME */ &&
        pArg->pPrivateDriverData != NULL &&
        pArg->PrivateDriverDataSize >= sizeof(AURORA_KMT_UMDFILENAMEINFO)) {
        AURORA_KMT_UMDFILENAMEINFO *info = pArg->pPrivateDriverData;
        HMODULE self = NULL;
        DWORD   n;

        AuroraUmdDiagRecord("  .UmdVersion", info->Version);
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCSTR)(void *)&D3DKMTQueryAdapterInfo,
                                &self))
            return AURORA_STATUS_UNSUCCESSFUL;
        n = GetModuleFileNameW(self, info->UmdFileName, 260);
        if (n == 0 || n >= 260)
            return AURORA_STATUS_UNSUCCESSFUL;
        DiagRecord("  -> answered with own module path");
        return 0;                        /* STATUS_SUCCESS */
    }

    /* The remaining types mirror Mesa's software D3DKMT.cpp (the tested
     * upstream software-UMD configuration), with the values re-checked
     * against the pinned d3dkmthk.h -- the pinned header numbers XBOX = 27
     * and PHYSICALADAPTERCOUNT = 30, which differ from older SDKs.
     * MEASURED sequence on the 26200 runtime so far:
     *   Type 1 (UMDRIVERNAME, KMTUMDVERSION_DX11) -> Type 11
     *   (CHECKDRIVERUPDATESTATUS) -> negotiation + our version list ->
     *   Type 1 again (KMTUMDVERSION_DX10) -> Type 11 -> Type 27 (XBOX) ->
     *   CalcPrivateDeviceSize(D3D10_0_7) -> D3DKMTCreateDevice. */
    switch (pArg->Type) {
    case 11: /* KMTQAITYPE_CHECKDRIVERUPDATESTATUS: d3dkmthk.h:2374 */
    case 27: /* KMTQAITYPE_XBOX:                    d3dkmthk.h:2396 */
        if (pArg->pPrivateDriverData != NULL &&
            pArg->PrivateDriverDataSize >= sizeof(UINT32)) {
            *(UINT32 *)pArg->pPrivateDriverData = 0;   /* FALSE */
            DiagRecord("  -> answered FALSE");
            return 0;
        }
        break;
    case 3:  /* KMTQAITYPE_GETSEGMENTSIZE: D3DKMT_SEGMENTSIZEINFO, three
              * UINT64s.  Mesa reports 3 GiB shared, no dedicated. */
        if (pArg->pPrivateDriverData != NULL &&
            pArg->PrivateDriverDataSize >= 3 * sizeof(UINT64)) {
            UINT64 *seg = pArg->pPrivateDriverData;
            seg[0] = 0;                                /* dedicated video  */
            seg[1] = 0;                                /* dedicated system */
            seg[2] = 3ull << 30;                       /* shared system    */
            DiagRecord("  -> answered segment sizes");
            return 0;
        }
        break;
    case 13: /* KMTQAITYPE_DRIVERVERSION: d3dkmthk.h:2376 */
        if (pArg->pPrivateDriverData != NULL &&
            pArg->PrivateDriverDataSize >= sizeof(UINT32)) {
            *(UINT32 *)pArg->pPrivateDriverData = 1000; /* WDDM_1_0 */
            DiagRecord("  -> answered WDDM_1_0");
            return 0;
        }
        break;
    case 30: /* KMTQAITYPE_PHYSICALADAPTERCOUNT: d3dkmthk.h:2399 */
        if (pArg->pPrivateDriverData != NULL &&
            pArg->PrivateDriverDataSize >= sizeof(UINT32)) {
            *(UINT32 *)pArg->pPrivateDriverData = 1;
            DiagRecord("  -> answered 1 physical adapter");
            return 0;
        }
        break;
    case 31: /* KMTQAITYPE_PHYSICALADAPTERDEVICEIDS: zeros, like Mesa */
        if (pArg->pPrivateDriverData != NULL) {
            ZeroMemory(pArg->pPrivateDriverData, pArg->PrivateDriverDataSize);
            DiagRecord("  -> answered zeroed device ids");
            return 0;
        }
        break;
    case 15: /* KMTQAITYPE_ADAPTERTYPE:        d3dkmthk.h:2378 */
    case 57: /* KMTQAITYPE_ADAPTERTYPE_RENDER: d3dkmthk.h:2432.  MEASURED on
              * both guest and WinPE: queried right after CreateDevice; the
              * NOT_IMPLEMENTED answer preceded DXGI_ERROR_DEVICE_REMOVED.
              * D3DKMT_ADAPTERTYPE bits (:1991-1993): bit0 RenderSupported,
              * bit1 DisplaySupported, bit2 SoftwareDevice -- a software
              * render adapter is 0x5. */
        if (pArg->pPrivateDriverData != NULL &&
            pArg->PrivateDriverDataSize >= sizeof(UINT32)) {
            *(UINT32 *)pArg->pPrivateDriverData = 0x5;
            DiagRecord("  -> answered Render|Software (0x5)");
            return 0;
        }
        break;
    case 77: /* KMTQAITYPE_WDDM_3_0_CAPS: d3dkmthk.h:2462.  All-zero is the
              * fail-closed "none of it" answer for a caps word. */
        if (pArg->pPrivateDriverData != NULL) {
            ZeroMemory(pArg->pPrivateDriverData, pArg->PrivateDriverDataSize);
            DiagRecord("  -> answered zeroed WDDM 3.0 caps");
            return 0;
        }
        break;
    default:
        break;
    }

    /* Mesa's default: zero the payload so the caller never reads stack
     * garbage, then refuse. */
    if (pArg->pPrivateDriverData != NULL)
        ZeroMemory(pArg->pPrivateDriverData, pArg->PrivateDriverDataSize);
    DiagRecord("  -> NOT_IMPLEMENTED");
    return AURORA_STATUS_NOT_IMPLEMENTED;
}

/* --------------------------------------------------------------------------
 * The software device surface, at Mesa parity: a software adapter has no
 * kernel side, so a device is just a non-zero handle and state queries have
 * constant answers.  Layouts are declared locally (stdint-shaped) because
 * this TU deliberately avoids the full d3dkmthk.h include; each mirrors the
 * pinned header's struct and is used only for the fields written.
 * ------------------------------------------------------------------------ */

typedef struct AURORA_KMT_CREATEDEVICE {
    union {
        UINT32 hAdapter;
        void  *pAdapter;                /* widens the union to pointer size */
    };
    UINT32 Flags;
    UINT32 hDevice;                     /* out */
    void  *pCommandBuffer;              /* out, legacy: left NULL */
    UINT32 CommandBufferSize;
    void  *pAllocationList;
    UINT32 AllocationListSize;
    void  *pPatchLocationList;
    UINT32 PatchLocationListSize;
} AURORA_KMT_CREATEDEVICE;

__declspec(dllexport) AURORA_NTSTATUS APIENTRY
D3DKMTCreateDevice(AURORA_KMT_CREATEDEVICE *pArg)
{
    DiagRecord("D3DKMTCreateDevice");
    if (pArg == NULL)
        return AURORA_STATUS_INVALID_PARAMETER;
    pArg->hDevice             = 1;      /* Mesa: any non-zero handle */
    pArg->pCommandBuffer      = NULL;
    pArg->CommandBufferSize   = 0;
    pArg->pAllocationList     = NULL;
    pArg->AllocationListSize  = 0;
    pArg->pPatchLocationList  = NULL;
    pArg->PatchLocationListSize = 0;
    DiagRecord("  -> hDevice = 1");
    return 0;
}

__declspec(dllexport) AURORA_NTSTATUS APIENTRY
D3DKMTDestroyDevice(const void *pArg)
{
    (void)pArg;
    DiagRecord("D3DKMTDestroyDevice -> success");
    return 0;
}

__declspec(dllexport) AURORA_NTSTATUS APIENTRY
D3DKMTCloseAdapter(const void *pArg)
{
    (void)pArg;
    DiagRecord("D3DKMTCloseAdapter -> success");
    return 0;
}

/* D3DKMT_GETDEVICESTATE: hDevice, StateType, then a union.  StateType 1 is
 * EXECUTION (answer ACTIVE = 1), 2 is PRESENT (zeroed stats), 3 is RESET
 * (zero).  Mirrors Mesa's D3DKMTGetDeviceState. */
typedef struct AURORA_KMT_GETDEVICESTATE {
    UINT32 hDevice;
    UINT32 StateType;
    union {
        UINT32 ExecutionState;
        BYTE   Blob[72];
    };
} AURORA_KMT_GETDEVICESTATE;

__declspec(dllexport) AURORA_NTSTATUS APIENTRY
D3DKMTGetDeviceState(AURORA_KMT_GETDEVICESTATE *pArg)
{
    if (pArg == NULL)
        return AURORA_STATUS_INVALID_PARAMETER;
    AuroraUmdDiagRecord("D3DKMTGetDeviceState.StateType", pArg->StateType);
    switch (pArg->StateType) {
    case 1:                                  /* D3DKMT_DEVICESTATE_EXECUTION */
        pArg->ExecutionState = 1;            /* D3DKMT_DEVICEEXECUTION_ACTIVE */
        return 0;
    case 2:                                  /* D3DKMT_DEVICESTATE_PRESENT */
    case 3:                                  /* D3DKMT_DEVICESTATE_RESET */
        ZeroMemory(pArg->Blob, sizeof pArg->Blob);
        return 0;
    default:
        return AURORA_STATUS_INVALID_PARAMETER;
    }
}

__declspec(dllexport) AURORA_NTSTATUS APIENTRY
D3DKMTWaitForVerticalBlankEvent(const void *pArg)
{
    (void)pArg;
    DiagRecord("D3DKMTWaitForVerticalBlankEvent -> success");
    return 0;
}

/* D3DKMT_OPENADAPTERFROMHDC: HDC in; hAdapter, LUID, VidPnSourceId out. */
typedef struct AURORA_KMT_OPENADAPTERFROMHDC {
    void  *hDc;
    UINT32 hAdapter;
    LUID   AdapterLuid;
    UINT32 VidPnSourceId;
} AURORA_KMT_OPENADAPTERFROMHDC;

__declspec(dllexport) AURORA_NTSTATUS APIENTRY
D3DKMTOpenAdapterFromHdc(AURORA_KMT_OPENADAPTERFROMHDC *pArg)
{
    DiagRecord("D3DKMTOpenAdapterFromHdc");
    if (pArg == NULL)
        return AURORA_STATUS_INVALID_PARAMETER;
    pArg->hAdapter            = 1;
    pArg->AdapterLuid.LowPart = 0;
    pArg->AdapterLuid.HighPart = 0;
    pArg->VidPnSourceId       = 1;
    return 0;
}
AURORA_KMT_DIAG_STUB(D3DKMTGetContextSchedulingPriority)
AURORA_KMT_DIAG_STUB(D3DKMTGetDisplayModeList)
AURORA_KMT_DIAG_STUB(D3DKMTGetMultisampleMethodList)
AURORA_KMT_DIAG_STUB(D3DKMTGetRuntimeData)
AURORA_KMT_DIAG_STUB(D3DKMTGetSharedPrimaryHandle)
AURORA_KMT_DIAG_STUB(D3DKMTLock)
AURORA_KMT_DIAG_STUB(D3DKMTOpenResource)
AURORA_KMT_DIAG_STUB(D3DKMTPresent)
AURORA_KMT_DIAG_STUB(D3DKMTQueryAllocationResidency)
AURORA_KMT_DIAG_STUB(D3DKMTQueryResourceInfo)
AURORA_KMT_DIAG_STUB(D3DKMTRender)
AURORA_KMT_DIAG_STUB(D3DKMTSetAllocationPriority)
AURORA_KMT_DIAG_STUB(D3DKMTSetContextSchedulingPriority)
AURORA_KMT_DIAG_STUB(D3DKMTSetDisplayMode)
AURORA_KMT_DIAG_STUB(D3DKMTSetDisplayPrivateDriverFormat)
AURORA_KMT_DIAG_STUB(D3DKMTSetGammaRamp)
AURORA_KMT_DIAG_STUB(D3DKMTSetVidPnSourceOwner)
AURORA_KMT_DIAG_STUB(D3DKMTSignalSynchronizationObject)
AURORA_KMT_DIAG_STUB(D3DKMTUnlock)
AURORA_KMT_DIAG_STUB(D3DKMTUnregisterTrimNotification)
AURORA_KMT_DIAG_STUB(D3DKMTWaitForSynchronizationObject)
