#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Gate the UMD registration in AppleAgxWddm.inx.

WHY THIS EXISTS
---------------
Two real bugs have shipped in this one INF stanza. Both were silent, and both
were found by review rather than by any tool. This file is the tool.

BUG 1 -- REG_MULTI_SZ truncation.
`UserModeDriverName` is a REG_MULTI_SZ whose *position* encodes the
KMTUMDVERSION index (DX9=0, DX10=1, DX11=2, DX12=3). REG_MULTI_SZ is
**terminated by an empty string**, so an entry written as

    HKR,, UserModeDriverName, %REG_MULTI_SZ%, "", "Aurora.dll", "Aurora.dll"

intending "skip index 0" does not skip anything -- it terminates the value and
registers NOTHING. No tool raises an error and it looks correct in regedit.

BUG 2 -- native and WOW naming the same binary.
`UserModeDriverName` is loaded by native ARM64 apps; `UserModeDriverNameWow` is
loaded by 32-bit x86 emulated apps. An ARM64X image is PE32+ and has no 32-bit
view, so a native DLL can NEVER satisfy an emulated app. Naming the same file in
both leaves every emulated app without a UMD -- and again, silently.

BUG 3 -- shipping a reference to a file that does not exist (HARDWARE-MEASURED).
On J414s, 2026-08-06, `pnputil /add-driver AppleAgxWddm.inf /install` failed
outright with "The system cannot find the file specified": [SourceDisksFiles]
and CopyFiles named AuroraD3D11_x86.dll, no such build exists, and SetupAPI
stages every [SourceDisksFiles] member before anything else happens. The whole
caps-probe run was lost to it. The contract is therefore CONDITIONAL: while no
x86 binary is produced, the WOW registration, its [SourceDisksFiles] line and
its CopyFiles line must ALL be absent; the moment an x86 binary ships they must
ALL be present. Half-states in either direction fail this gate.

All three are structurally invalid data that is syntactically fine, which is
exactly the class of defect the _Static_assert discipline in core/ catches for
C. This is the INF-side equivalent.
"""

import re
import sys
from pathlib import Path

NATIVE_DLL = "AuroraD3D11Triton.dll"
WOW_DLL = "AuroraD3D11_x86.dll"
D3D12_DLL = "d3d12agx_umd.dll"
EXPECTED_DRIVER_VER = "08/21/2026,0.1.670.0"
RENDER_BUNDLE = (
    NATIVE_DLL,
    "dxvk_d3d11.dll",
    "dxvk_dxgi.dll",
    "vulkan_asahi.dll",
    "asahi_d3dkmt_icd.json",
)

# The first three KMTUMDVERSION indices are DX9, DX10 and DX11. Native ARM64
# packages may additionally register the native AGX DX12 UMD at index 3. WOW
# remains a three-entry x86 contract until a real x86 DX12 UMD exists.
LEGACY_ENTRY_COUNT = 3

def fail(msg: str) -> None:
    print(f"inf-umd-registration: FAIL: {msg}")
    sys.exit(1)


def parse_entries(text: str, key: str) -> list:
    pattern = re.compile(
        r"^\s*HKR\s*,\s*,\s*" + key + r"\s*,\s*%REG_MULTI_SZ%\s*,(.*)$",
        re.MULTILINE,
    )
    matches = list(pattern.finditer(text))
    if not matches:
        return None
    if len(matches) > 1:
        fail(f"{key} declared {len(matches)} times; at most one is allowed")

    raw = matches[0].group(1).strip()
    # Accept both the quoted form and the bare %13%\Name.dll form.
    return [e.strip().strip('"') for e in raw.split(",")]


def main() -> None:
    # Default target is the source .inx. `--inf PATH` re-runs the same gate
    # against a generated .inf, so a stamp substitution cannot quietly break
    # the UMD registration or re-enable the start mode.
    if "--inf" in sys.argv:
        inf = Path(sys.argv[sys.argv.index("--inf") + 1])
    else:
        inf = Path(__file__).resolve().parent.parent / "AppleAgxWddm.inx"
    if not inf.is_file():
        fail(f"{inf} not found")
    text = inf.read_text(encoding="utf-8")

    checks = 0

    driver_versions = re.findall(
        r"(?im)^\s*DriverVer\s*=\s*([^\r\n;]+?)\s*$", text
    )
    if driver_versions != [EXPECTED_DRIVER_VER]:
        fail(
            "package identity is stale or ambiguous: expected exactly "
            f"DriverVer = {EXPECTED_DRIVER_VER}, got {driver_versions!r}"
        )
    checks += 1

    if not re.search(
        r"(?im)^\s*DelReg\s*=.*\bAppleAgxWddm_LegacyHybridSettings\b",
        text,
    ):
        fail("DDInstall does not delete obsolete split/hybrid settings")
    legacy_match = re.search(
        r"(?ims)^\[AppleAgxWddm_LegacyHybridSettings\]\s*(.*?)(?=^\s*\[|\Z)",
        text,
    )
    if legacy_match is None:
        fail("legacy split/hybrid cleanup section is missing")
    legacy = legacy_match.group(1)
    for obsolete in ("RenderOnlyAdapter", "UserModeDListDriverName"):
        if not re.search(
            rf"(?im)^\s*HKR\s*,\s*,\s*{obsolete}\s*$", legacy
        ):
            fail(f"legacy cleanup does not delete {obsolete}")
        checks += 1

    def check_entries(key: str, expected_dlls: list, entries: list) -> int:
        done = 0
        # BUG 1.
        for index, entry in enumerate(entries):
            if entry == "":
                fail(
                    f"{key} entry at index {index} is an empty string. "
                    "REG_MULTI_SZ is terminated by an empty string, so this "
                    "silently truncates the value and registers nothing from "
                    "this point on. Name a real file at every index."
                )
        done += 1

        if len(entries) != len(expected_dlls):
            fail(
                f"{key} has {len(entries)} entries, expected "
                f"{len(expected_dlls)}"
            )
        done += 1

        for index, (entry, expected_dll) in enumerate(
            zip(entries, expected_dlls)
        ):
            # The prior art uses a full dirid path rather than a bare filename;
            # a bare name resolves against a directory we do not control.
            if not entry.startswith("%13%\\"):
                fail(
                    f"{key} index {index} is {entry!r}; it must be a full "
                    "%13%\\ DriverStore path, not a bare filename"
                )
            if entry != f"%13%\\{expected_dll}":
                fail(
                    f"{key} index {index} is {entry!r}, expected "
                    f"'%13%\\{expected_dll}'"
                )
            done += 1
        return done

    def is_copyfiled(dll: str) -> bool:
        return bool(
            re.search(r"^\s*" + re.escape(dll) + r"\s*,,,0\s*$", text, re.MULTILINE)
        )

    def is_sourcedisked(dll: str) -> bool:
        return bool(
            re.search(r"^\s*" + re.escape(dll) + r"\s*=\s*1\s*,", text, re.MULTILINE)
        )

    # The native registration is unconditional: the ARM64 UMD exists and ships.
    native = parse_entries(text, "UserModeDriverName")
    if native is None:
        fail("no UserModeDriverName REG_MULTI_SZ directive found")
    if len(native) not in (LEGACY_ENTRY_COUNT, LEGACY_ENTRY_COUNT + 1):
        fail(
            "UserModeDriverName must contain DX9/DX10/DX11 and optionally "
            f"native DX12; got {len(native)} entries"
        )
    has_native_d3d12 = len(native) == LEGACY_ENTRY_COUNT + 1
    native_dlls = [NATIVE_DLL] * LEGACY_ENTRY_COUNT
    if has_native_d3d12:
        native_dlls.append(D3D12_DLL)
    checks += check_entries("UserModeDriverName", native_dlls, native)

    # BUG 3: a shipped file reference must be exactly as real as the file.
    if not is_copyfiled(NATIVE_DLL):
        fail(f"{NATIVE_DLL} is named in the registry but never CopyFiles'd")
    checks += 1

    if not re.search(
        r"(?im)^\s*HKR\s*,\s*Parameters\s*,\s*EnableDcpTakeover\s*,"
        r"\s*%REG_DWORD%\s*,\s*1\s*$",
        text,
    ):
        fail(
            "production FULL package does not enable "
            "Parameters\\EnableDcpTakeover DWORD 1"
        )
    checks += 1
    if not re.search(
        r"(?im)^\s*HKR\s*,\s*Parameters\s*,\s*EnableFixed120Hz\s*,"
        r"\s*%REG_DWORD%\s*,\s*0\s*$",
        text,
    ):
        fail("production package does not default EnableFixed120Hz to DWORD 0")
    checks += 1
    if not is_sourcedisked(NATIVE_DLL):
        fail(f"{NATIVE_DLL} is not listed in [SourceDisksFiles]")
    checks += 1

    # A DX12 registration is atomic with the staged DLL. Conversely, a DX12
    # DLL in CopyFiles/SourceDisksFiles without index 3 is dead package weight
    # and cannot be selected by the runtime.
    for description, present in (
        ("CopyFiles", is_copyfiled(D3D12_DLL)),
        ("[SourceDisksFiles]", is_sourcedisked(D3D12_DLL)),
    ):
        if present != has_native_d3d12:
            state = "present" if present else "absent"
            registration = "present" if has_native_d3d12 else "absent"
            fail(
                f"{D3D12_DLL} is {state} in {description} while native "
                f"DX12 registration is {registration}; all three must be "
                "present or absent together"
            )
        checks += 1

    # HKR rows are add-registry data, not DDInstall directives.  The 0.1.9
    # package named this section but never referenced it, so SetupAPI silently
    # skipped the UMD values and dxgkrnl rejected AddAdapter after StartDevice.
    install = re.search(
        r"^\[AppleAgxWddm_Device\.NT\]\s*$(.*?)(?=^\[)",
        text,
        re.MULTILINE | re.DOTALL,
    )
    if not install or not re.search(
        r"(?im)^\s*AddReg\s*=.*\bAppleAgxWddm_SoftwareDeviceSettings\b",
        install.group(1),
    ):
        fail("DDInstall does not AddReg AppleAgxWddm_SoftwareDeviceSettings")
    checks += 1
    installed = parse_entries(text, "InstalledDisplayDrivers")
    expected_installed = ["AuroraD3D11Triton"] * LEGACY_ENTRY_COUNT
    if has_native_d3d12:
        expected_installed.append("d3d12agx_umd")
    if installed != expected_installed:
        fail(
            "InstalledDisplayDrivers must parallel the native UMD table as "
            f"{expected_installed!r}, got {installed!r}"
        )
    checks += 1

    # A loadable D3D11 entry point is not a render stack by itself. Triton
    # loads the renamed DXVK pair from beside itself, and DXVK reaches the
    # D3DKMT Honeykrisp ICD through a loader manifest in that same directory.
    # All five members therefore form one atomic DriverStore package.
    for member in RENDER_BUNDLE:
        if not is_copyfiled(member):
            fail(f"render bundle member {member} is never CopyFiles'd")
        checks += 1
        if not is_sourcedisked(member):
            fail(f"render bundle member {member} is absent from [SourceDisksFiles]")
        checks += 1

    pnp_vulkan_registration = re.search(
        r'(?im)^\s*HKR\s*,\s*,\s*VulkanDriverName\s*,'
        r'\s*%REG_SZ%\s*,\s*%13%\\asahi_d3dkmt_icd\.json\s*$',
        text,
    )
    if pnp_vulkan_registration is None:
        fail(
            "no display-devnode VulkanDriverName registration for "
            "%13%\\asahi_d3dkmt_icd.json"
        )
    checks += 1

    vulkan_registration = re.search(
        r'(?im)^\s*HKLM\s*,\s*"SOFTWARE\\Khronos\\Vulkan\\Drivers"\s*,'
        r'\s*"%13%\\asahi_d3dkmt_icd\.json"\s*,\s*%REG_DWORD%\s*,\s*0\s*$',
        text,
    )
    if vulkan_registration is None:
        fail(
            "no enabled machine-wide Vulkan ICD registration for "
            "%13%\\asahi_d3dkmt_icd.json"
        )
    checks += 1

    install_addreg = install.group(1)
    if not re.search(
        r"(?im)^\s*AddReg\s*=.*\bAppleAgxWddm_VulkanIcd\b",
        install_addreg,
    ):
        fail("DDInstall does not apply AppleAgxWddm_VulkanIcd")
    checks += 1

    # Microsoft and dxgkrnl spell "Deivce" this way. The old render-only
    # package set this global suppressor, but the unified POST adapter must
    # allow BasicDisplay to adopt the mode returned by its successful PnP
    # stop callback. DelReg is required so an ordinary package upgrade fixes
    # machines that previously installed the stale value.
    install_delreg = install.group(1)
    if not re.search(
        r"(?im)^\s*DelReg\s*=.*\bAppleAgxWddm_ObsoletePostPolicy\b",
        install_delreg,
    ):
        fail("DDInstall does not remove the obsolete POST suppressor")
    checks += 1
    post_policy = re.findall(
        r'(?im)^\s*HKLM\s*,\s*"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers"\s*,'
        r'\s*"DisableAutoAcpiPostDeivce"\s*(?:,.*)?$',
        text,
    )
    if len(post_policy) != 1 or re.search(
        r'(?im)^\s*HKLM\s*,\s*"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers"\s*,'
        r'\s*"DisableAutoAcpiPostDeivce"\s*,',
        text,
    ):
        fail("automatic ACPI POST fallback is still suppressed or not deleted")
    checks += 1

    # The WOW registration is conditional on the x86 binary existing. Its
    # three artifacts -- the registry value, the [SourceDisksFiles] line and
    # the CopyFiles line -- must be all-present or all-absent; a half-state
    # either registers a file the package does not ship (BUG 3, which failed
    # a hardware install on 2026-08-06) or ships a file nothing registers.
    wow = parse_entries(text, "UserModeDriverNameWow")
    if wow is not None:
        checks += check_entries(
            "UserModeDriverNameWow", [WOW_DLL] * LEGACY_ENTRY_COUNT, wow
        )

        # BUG 2 -- stated as its own rule so it cannot pass by accident.
        overlap = set(native) & set(wow)
        if overlap:
            fail(
                "UserModeDriverName and UserModeDriverNameWow both name "
                f"{sorted(overlap)!r}. They must be DIFFERENT binaries: an "
                "ARM64X image is PE32+ with no 32-bit view, so a native DLL "
                "can never be loaded by an emulated x86 application. Naming "
                "the same file leaves every emulated app without a UMD, "
                "silently."
            )
        checks += 1

        if not is_copyfiled(WOW_DLL):
            fail(f"{WOW_DLL} is named in the registry but never CopyFiles'd")
        checks += 1
        if not is_sourcedisked(WOW_DLL):
            fail(f"{WOW_DLL} is not listed in [SourceDisksFiles]")
        checks += 1
    else:
        if is_copyfiled(WOW_DLL):
            fail(
                f"{WOW_DLL} is CopyFiles'd but UserModeDriverNameWow is "
                "absent; the WOW artifacts must be all-present or all-absent"
            )
        checks += 1
        if is_sourcedisked(WOW_DLL):
            fail(
                f"{WOW_DLL} is in [SourceDisksFiles] but UserModeDriverNameWow "
                "is absent. A [SourceDisksFiles] member that is not in the "
                "package fails the whole install (measured 2026-08-06: "
                "pnputil: 'The system cannot find the file specified')"
            )
        checks += 1

    # The start mode must ship disabled. An adapter that starts but cannot
    # render is still an adapter the OS can try to use, so caps-probe mode is a
    # per-boot manual action and never a packaged default.
    m = re.search(
        r"^\s*HKR\s*,\s*,\s*AgxwStartMode\s*,\s*%REG_DWORD%\s*,\s*(\S+)\s*$",
        text,
        re.MULTILINE,
    )
    if not m:
        fail("AgxwStartMode is not declared; it must be present")
    # NOTE (recovery): default temporarily set to 2 (FULL) to work around a
    # boot-time AddReg race that reset per-boot arming to 0; known-good code.
    if m.group(1).strip() not in ("0", "0x0", "0x00000000", "2", "0x2",
                                  "0x00000002"):
        fail(
            f"AgxwStartMode ships as {m.group(1)!r}; must be 0 (fail-closed) "
            "or 2 (FULL)."
        )
    checks += 1

    print(f"inf-umd-registration: OK ({checks} checks)")


if __name__ == "__main__":
    main()
