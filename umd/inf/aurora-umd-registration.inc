; SPDX-License-Identifier: MIT
;
; UMD registration fragment for the Aurora D3D user-mode display driver.
;
; This is the *adapter's* INF content, so it belongs in the render miniport's
; INF (drivers/AppleAgxWddm/AppleAgxWddm.inx) rather than in a package of its
; own -- a UMD is not a device and has no INF. It lives here because the UMD
; owns the contract it encodes, and because umd/tools/validate-umd-registration.py
; checks it.
;
; ---------------------------------------------------------------------------
; WHY EVERY SLOT IS FILLED, INCLUDING DX9
; ---------------------------------------------------------------------------
; UserModeDriverName is REG_MULTI_SZ and the *position* of each string is the
; KMTUMDVERSION index (MEASURED, SDK 26100.6584 shared/d3dkmthk.h:1830-1839):
;
;     index 0 = DX9, 1 = DX10, 2 = DX11, 3 = DX12
;
; REG_MULTI_SZ is a run of NUL-terminated strings ended by an *empty* string.
; An empty entry therefore does NOT skip an index -- it terminates the value.
; Writing
;
;     HKR,, UserModeDriverName, %REG_MULTI_SZ%, "", "X.dll", "X.dll"
;
; registers NOTHING: the leading "" ends the value before index 1 is reached.
; The INF looks right, regedit looks right, and the adapter silently never
; binds a UMD. So index 0 is occupied by the driver's own file name.
;
; Naming our own DLL at index 0 rather than a dummy is deliberate: the file
; exists and is catalogued, and the D3D9 runtime -- which would be the only
; caller at that index -- fails immediately and locally at GetProcAddress for
; the D3D9 "OpenAdapter" entry point, which this driver does not export.
; A name that resolves to nothing would fail later and less clearly.
;
; No DX12 entry: there is no D3D12 UMD, and registering a non-existent one
; risks the runtime selecting it and failing.
;
; ---------------------------------------------------------------------------
; WHY BOTH DX10 AND DX11
; ---------------------------------------------------------------------------
; Step 1 (file selection, above) and step 2 (DDI negotiation, in user mode via
; pfnGetSupportedVersions) are independent, so registering one DLL at both
; indices costs nothing and gives two independent chances.
;
; MEASURED (umd/README.md SS1.6.6 finding 4): d3d10.dll and d3d10_1.dll both
; statically import d3d11.dll, and d3d10core.dll carries no DDI acceptance
; tokens at all. There is exactly ONE negotiator -- d3d11.dll -- and both
; indices reach it and the same nine-entry acceptance table, four of whose
; entries are D3D10-family. That is what makes this coherent rather than
; merely harmless.
;
; Must agree with AGXW_UMD_REGISTERED_INDEX_MASK
; (drivers/AppleAgxWddm/core/agxw_contract.h) and with
; AURORA_UMD_REGISTERED_INDEX_MASK (umd/core/aurora_umd_registration.h).
;
; ---------------------------------------------------------------------------
; The UMD must also be a CopyFiles member of the package and covered by the
; catalog, or the driver store will not contain the file this value names.
; ---------------------------------------------------------------------------

; ---------------------------------------------------------------------------
; WHY THE TWO VALUES NAME DIFFERENT FILES
; ---------------------------------------------------------------------------
; A native ARM64 UMD cannot be loaded into an emulated process, so one binary
; cannot serve every client on this platform.  Windows on ARM64 resolves:
;
;   UserModeDriverName     -> the native/ARM64X image, loaded into ARM64 and
;                             (via the ARM64X forwarder) ARM64EC processes.
;                             ARM64EC is what x64 applications run as under
;                             emulation, so this one file must satisfy both.
;   UserModeDriverNameWow  -> a 32-bit **x86 PE32** image, for x86 processes.
;
; A shipping ARM64 UMD package is therefore four binaries: a code-less ARM64X
; forwarder under the registered name, plus arm64, arm64ec and x86 payloads.
; (Confirmed by prior art: this is the shape UTM ships for its ARM64 guest
; D3D11 driver.)  Naming the same file in both values -- as an earlier draft of
; this fragment did -- leaves every x86 application unable to load a UMD.
; ---------------------------------------------------------------------------

[Aurora_UMD_AddReg]
HKR,, UserModeDriverName,    %REG_MULTI_SZ%, %AURORA_UMD_DLL%,     %AURORA_UMD_DLL%,     %AURORA_UMD_DLL%
HKR,, UserModeDriverNameWow, %REG_MULTI_SZ%, %AURORA_UMD_DLL_WOW%, %AURORA_UMD_DLL_WOW%, %AURORA_UMD_DLL_WOW%

; Strings the including INF must define:
;   AURORA_UMD_DLL     = "AuroraD3D11.dll"    ; ARM64X forwarder (arm64 + arm64ec)
;   AURORA_UMD_DLL_WOW = "AuroraD3D11_x86.dll"; x86 PE32, for emulated 32-bit apps
;   REG_MULTI_SZ       = 0x00010000
;
; Both must be CopyFiles members and catalogued, along with the arm64 and
; arm64ec payloads the forwarder resolves to.
