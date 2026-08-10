# SPDX-License-Identifier: MIT
# Fail-closed installer, mode switch and first-FULL-result decoder for the
# exact signed AppleAgxWddm 0.1.132.0 package. Windows PowerShell 5.1 compatible.
<#
.SYNOPSIS
Verifies, stages and controls the separate-HID AppleAgxWddm FULL experiment.

.DESCRIPTION
StagePackage only adds the pinned package to DriverStore. InstallNtas0024 is a
separate explicit action and refuses a Root probe device. SetMode2AndRestart
requires fresh first-result telemetry, restarts only the resolved NTAS0024
instance, then restores the registry to mode 0 for the next PnP start. It never
clears evidence. No action removes a driver package or changes NTAS0023.

.EXAMPLE
.\manage-apple-agx-wddm-full.ps1 -Action VerifyPackage -PackageDirectory C:\agxw\package
.EXAMPLE
.\manage-apple-agx-wddm-full.ps1 -Action StagePackage -PackageDirectory C:\agxw\package
.EXAMPLE
.\manage-apple-agx-wddm-full.ps1 -Action InstallNtas0024 -PackageDirectory C:\agxw\package
.EXAMPLE
.\manage-apple-agx-wddm-full.ps1 -Action SetMode0AndRestart
.\manage-apple-agx-wddm-full.ps1 -Action ClearFirstResult
.\manage-apple-agx-wddm-full.ps1 -Action SetMode2AndRestart
.\manage-apple-agx-wddm-full.ps1 -Action DecodeFirstResult -Json
.\manage-apple-agx-wddm-full.ps1 -Action DecodeFirmwareBootTrace -Json
.\manage-apple-agx-wddm-full.ps1 -Action DecodeAscBootTrace -Json
#>

[CmdletBinding()]
param(
    [ValidateSet(
        "VerifyPackage",
        "StagePackage",
        "InstallNtas0024",
        "Status",
        "SetMode0",
        "SetMode0AndRestart",
        "ClearFirstResult",
        "SetMode2AndRestart",
        "DecodeFirstResult",
        "DecodeFirmwareBootTrace",
        "DecodeAscBootTrace",
        "DecodeHex"
    )]
    [string]$Action = "Status",

    [string]$PackageDirectory = "",

    [ValidateRange(1, 120)]
    [int]$NativeTimeoutSeconds = 30,

    [string]$TelemetryHex = "",

    [switch]$Json
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$script:ExpectedVersion = "0.1.132.0"
$script:ExpectedDriverDate = "08/10/2026"
$script:PhysicalHardwareId = "ACPI\NTAS0024"
$script:LegacyHardwareId = "ACPI\NTAS0023"
$script:ExpectedService = "AppleAgxWddm"
$script:DisplayClassGuid = "{4d36e968-e325-11ce-bfc1-08002be10318}"
$script:FullResultName = "AgxwFullStartFirstResult"
$script:FullResultValidName = "AgxwFullStartFirstResultValid"
$script:FirmwareBootTraceName = "AgxwFirmwareBootTrace"
$script:AscBootTraceName = "AgxwAscBootTrace"
$script:FullResultCommit = [uint32]0x56584741 # AGXV, little-endian

# These hashes identify the complete signed 0.1.132.0 candidate, including the
# rendering UMD/backend/ICD and catalog signature. A later rebuild is a
# different candidate and must update every value deliberately.
$script:ExpectedHashes = [ordered]@{
    "AppleAgxWddm.inf"          = "6de5ab6a0cdbcc0aac376e4aeba9be7c0d46c8026158542458347fe03feb264e"
    "AppleAgxWddm.sys"          = "fa0e3c00166290290448ced28f48875d0df571901ed602ceb9e50058c2d46a2a"
    "AppleAgxWddm.cat"          = "c4e15c574ce8056e734758ea15d89f6dcc97ede951e81803a092ed4f359a87a0"
    "AuroraD3D11Triton.dll"     = "7e65e6c827bfce6b3269d9872e32af27466340a5b6af0486ebc27a6a842f0340"
    "dxvk_d3d11.dll"            = "bd70a72b46b990db5c0a8e3f5dbf7b21e1e1a5e863ab354dc97132401eb55ca2"
    "dxvk_dxgi.dll"             = "9d8d23a9a212b329f1d9375520366d32bb810b90de01dc7d89fbd3df86b85121"
    "vulkan_asahi.dll"          = "397cc4d6937d97b2b606ceed64027d716c2886eed5f2ccdc9c8b21e1aaee754e"
    "asahi_d3dkmt_icd.json"     = "e3d4e25b14f15c85b4a9e8405fadf6858f8ca2aa5607b1d3214d58c0e2a73e4f"
}

$script:StageNames = @(
    "resource-contract",
    "carveout-contract",
    "apertures",
    "interrupt-resource",
    "power-domains",
    "asc-cpu",
    "kernel-uat",
    "rtkit-transport",
    "firmware-handoff"
)

$script:RtkitBootStepNames = @(
    "IDLE",
    "CPU_START",
    "SEND_INIT",
    "WAIT_HELLO",
    "SEND_HELLO_ACK",
    "WAIT_EPMAP",
    "REPLY_EPMAP",
    "START_ENDPOINTS",
    "WAIT_IOP_POWER",
    "SEND_AP_POWER",
    "DONE",
    "SLEEP",
    "WAIT_AP_POWER",
    "DRAIN"
)

$script:RtkitResultNames = @{
    "0" = "OK"
    "1" = "NO_MESSAGE"
    "2" = "APP_MESSAGE"
    "-20" = "ERR_ARGUMENT"
    "-21" = "ERR_TRANSPORT"
    "-22" = "ERR_TIMEOUT"
    "-23" = "ERR_PROTOCOL"
    "-24" = "ERR_VERSION"
    "-25" = "ERR_BUFFER"
    "-26" = "ERR_CRASHED"
    "-27" = "ERR_NOT_READY"
    "-28" = "ERR_STATE"
}

$script:FirmwareFlagNames = @(
    "initdata-ready",
    "heaps-ready",
    "rtkit-booted",
    "power-auto-enabled",
    "firmware-endpoint-started",
    "doorbell-endpoint-started",
    "init-published",
    "device-control-sent",
    "kick-firmware-sent",
    "power-committed",
    "started",
    "transition-active",
    "recovery-required"
)

function Assert-Administrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    $role = [Security.Principal.WindowsBuiltInRole]::Administrator
    if (-not $principal.IsInRole($role)) {
        throw "Action '$Action' requires an elevated PowerShell session."
    }
}

function Resolve-PackageDirectory {
    $candidates = @()
    if (-not [string]::IsNullOrWhiteSpace($PackageDirectory)) {
        $candidates += [IO.Path]::GetFullPath($PackageDirectory)
    } else {
        # Works both beside stage\package and when copied into package itself.
        $candidates += (Join-Path $PSScriptRoot "package")
        $candidates += $PSScriptRoot
    }

    foreach ($candidate in $candidates) {
        $inf = Join-Path $candidate "AppleAgxWddm.inf"
        if (Test-Path -LiteralPath $inf -PathType Leaf) {
            return [IO.Path]::GetFullPath($candidate)
        }
    }
    throw "Package not found. Pass -PackageDirectory containing AppleAgxWddm.inf."
}

function Test-Package {
    $directory = Resolve-PackageDirectory
    $actualHashes = [ordered]@{}

    $privateKeys = @(Get-ChildItem -LiteralPath $directory -Filter "*.pfx" -File)
    if ($privateKeys.Count -ne 0) {
        throw "Refusing package directory containing a private-key PFX: $directory"
    }

    foreach ($entry in $script:ExpectedHashes.GetEnumerator()) {
        $path = Join-Path $directory $entry.Key
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            throw "Signed package member is missing: $path"
        }
        $actual = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actual -cne $entry.Value) {
            throw "SHA-256 mismatch for $($entry.Key): expected $($entry.Value), got $actual"
        }
        $actualHashes[$entry.Key] = $actual
    }

    $infPath = Join-Path $directory "AppleAgxWddm.inf"
    $infText = [IO.File]::ReadAllText($infPath)
    $expectedDriverVer = [regex]::Escape(
        "$($script:ExpectedDriverDate),$($script:ExpectedVersion)")
    if ($infText -notmatch "(?im)^\s*DriverVer\s*=\s*$expectedDriverVer\s*$") {
        throw "INF DriverVer is not the pinned $($script:ExpectedDriverDate),$($script:ExpectedVersion)."
    }
    if ($infText -notmatch '(?im)^\s*HKR,,\s*AgxwStartMode,\s*%REG_DWORD%,\s*0\s*$') {
        throw "INF does not ship fail-closed AgxwStartMode=0."
    }

    # Parse active model lines only. NTAS0023 occurs in comments explaining the
    # split HID and must not be mistaken for a binding.
    $modelIds = @()
    foreach ($line in ($infText -split "`r?`n")) {
        $active = ($line -split ";", 2)[0].Trim()
        if ($active -match '^[^=]+=[^,]+,\s*(?<id>(?:ACPI\\[^\s,]+|Root\\[^\s,]+))\s*$') {
            $modelIds += $Matches.id
        }
    }
    $modelIds = @($modelIds | Sort-Object -Unique)
    $expectedModels = @("ACPI\NTAS0024", "Root\AppleAgxWddm") | Sort-Object
    if (($modelIds.Count -ne $expectedModels.Count) -or
        (($modelIds -join "|") -cne ($expectedModels -join "|"))) {
        throw "INF model IDs are not exactly ACPI\NTAS0024 and Root\AppleAgxWddm: $($modelIds -join ', ')"
    }
    if ($modelIds -contains $script:LegacyHardwareId) {
        throw "Refusing an INF that actively binds $($script:LegacyHardwareId)."
    }

    foreach ($signedName in @(
        "AppleAgxWddm.sys",
        "AppleAgxWddm.cat",
        "AuroraD3D11Triton.dll",
        "dxvk_d3d11.dll",
        "dxvk_dxgi.dll",
        "vulkan_asahi.dll"
    )) {
        $signedPath = Join-Path $directory $signedName
        $signature = Get-AuthenticodeSignature -LiteralPath $signedPath
        if ($signature.Status -ne [Management.Automation.SignatureStatus]::Valid) {
            throw "Authenticode verification failed for ${signedName}: $($signature.Status) $($signature.StatusMessage)"
        }
        if ($null -eq $signature.SignerCertificate -or
            $signature.SignerCertificate.Subject -notlike '*CN=Windows OEM Test Cert 2017 (TEST ONLY)*') {
            throw "Unexpected signer for $signedName."
        }
    }

    return [pscustomobject]@{
        PackageDirectory = $directory
        DriverVersion = $script:ExpectedVersion
        DriverDate = $script:ExpectedDriverDate
        HardwareModels = $modelIds
        Hashes = [pscustomobject]$actualHashes
        Signature = "Valid: Windows OEM Test Cert 2017 (TEST ONLY)"
    }
}

function Invoke-NativeBounded {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string[]]$Arguments,
        [int[]]$AllowedExitCodes = @(0)
    )

    if (-not (Test-Path -LiteralPath $FilePath -PathType Leaf)) {
        throw "Native executable not found: $FilePath"
    }
    $quoted = @()
    foreach ($argument in $Arguments) {
        if ($argument.Contains('"')) {
            throw "Refusing a native argument containing a quote."
        }
        # All callers pass file names or instance IDs, never a trailing slash.
        $quoted += '"' + $argument + '"'
    }

    $startInfo = New-Object Diagnostics.ProcessStartInfo
    $startInfo.FileName = $FilePath
    $startInfo.Arguments = $quoted -join " "
    $startInfo.UseShellExecute = $false
    $startInfo.CreateNoWindow = $true
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true

    $process = New-Object Diagnostics.Process
    $process.StartInfo = $startInfo
    if (-not $process.Start()) {
        throw "Failed to start $FilePath."
    }
    $stdoutTask = $process.StandardOutput.ReadToEndAsync()
    $stderrTask = $process.StandardError.ReadToEndAsync()
    if (-not $process.WaitForExit($NativeTimeoutSeconds * 1000)) {
        try { $process.Kill() } catch { }
        throw "$FilePath exceeded the bounded $NativeTimeoutSeconds-second deadline."
    }
    $process.WaitForExit()
    $stdout = $stdoutTask.Result
    $stderr = $stderrTask.Result
    $exitCode = [int]$process.ExitCode
    $process.Dispose()

    if (-not [string]::IsNullOrWhiteSpace($stdout)) {
        Write-Host $stdout.TrimEnd()
    }
    if (-not [string]::IsNullOrWhiteSpace($stderr)) {
        Write-Host $stderr.TrimEnd()
    }
    if ($AllowedExitCodes -notcontains $exitCode) {
        throw "$FilePath failed with exit code $exitCode."
    }
    return [pscustomobject]@{ ExitCode = $exitCode; Stdout = $stdout; Stderr = $stderr }
}

function Get-EnumDevice {
    param(
        [Parameter(Mandatory = $true)][string]$HardwareId,
        [switch]$RequireWddmBinding
    )

    $enumRoot = "Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\" + $HardwareId
    if (-not (Test-Path -LiteralPath $enumRoot)) {
        throw "Required device is absent: $HardwareId"
    }
    $instances = @(Get-ChildItem -LiteralPath $enumRoot)
    if ($instances.Count -ne 1) {
        throw "Expected exactly one $HardwareId instance, found $($instances.Count)."
    }

    $enumPath = $instances[0].PSPath
    $properties = Get-ItemProperty -LiteralPath $enumPath
    $hardwareIds = @($properties.HardwareID)
    if ($hardwareIds -notcontains $HardwareId) {
        throw "Enumeration identity mismatch at $enumPath."
    }

    $driverRelative = if ($properties.PSObject.Properties.Name -contains "Driver") {
        [string]$properties.Driver
    } else { "" }
    $service = if ($properties.PSObject.Properties.Name -contains "Service") {
        [string]$properties.Service
    } else { "" }
    $classPath = $null
    $classProperties = $null

    if (-not [string]::IsNullOrWhiteSpace($driverRelative)) {
        if ($driverRelative -notmatch '^\{4d36e968-e325-11ce-bfc1-08002be10318\}\\[0-9]{4}$') {
            throw "Device Driver value is not a bounded Display class key: $driverRelative"
        }
        $classPath = "Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Class\" + $driverRelative
        $classProperties = Get-ItemProperty -LiteralPath $classPath
    }

    if ($RequireWddmBinding) {
        if ($service -cne $script:ExpectedService -or $null -eq $classProperties) {
            throw "$HardwareId is not bound to $($script:ExpectedService). Stage/install it first."
        }
        if ([string]$classProperties.MatchingDeviceId -ine $script:PhysicalHardwareId) {
            throw "Bound class key does not match $($script:PhysicalHardwareId)."
        }
        if ([string]$classProperties.DriverVersion -cne $script:ExpectedVersion) {
            throw "Bound driver version is '$($classProperties.DriverVersion)', expected '$($script:ExpectedVersion)'."
        }
    }

    return [pscustomobject]@{
        HardwareId = $HardwareId
        InstanceId = "$HardwareId\$($instances[0].PSChildName)"
        EnumPath = $enumPath
        EnumProperties = $properties
        DriverRelative = $driverRelative
        Service = $service
        ClassPath = $classPath
        ClassProperties = $classProperties
    }
}

function Get-LegacyBindingSnapshot {
    $root = "Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\" + $script:LegacyHardwareId
    if (-not (Test-Path -LiteralPath $root)) {
        return @("ABSENT")
    }
    $result = @()
    foreach ($instance in @(Get-ChildItem -LiteralPath $root | Sort-Object PSChildName)) {
        $p = Get-ItemProperty -LiteralPath $instance.PSPath
        $driver = if ($p.PSObject.Properties.Name -contains "Driver") { [string]$p.Driver } else { "" }
        $service = if ($p.PSObject.Properties.Name -contains "Service") { [string]$p.Service } else { "" }
        $result += "$($instance.PSChildName)|$driver|$service"
    }
    return $result
}

function Assert-NoRootProbeDevice {
    $rootProbe = "Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\Root\AppleAgxWddm"
    if (Test-Path -LiteralPath $rootProbe) {
        throw "Root\AppleAgxWddm exists. Remove the caps-probe node before installing the physical adapter."
    }
}

function Set-ExactVulkanIcdRegistration {
    $registryPath = "Registry::HKEY_LOCAL_MACHINE\SOFTWARE\Khronos\Vulkan\Drivers"
    if (-not (Test-Path -LiteralPath $registryPath)) {
        throw "Vulkan ICD registry key is absent after package install."
    }
    $properties = Get-ItemProperty -LiteralPath $registryPath
    $exact = 0
    $disabled = 0
    foreach ($property in $properties.PSObject.Properties) {
        if ($property.Name -notmatch '(?i)\\asahi_d3dkmt_icd\.json$') {
            continue
        }
        $manifest = [string]$property.Name
        $directory = Split-Path -Parent $manifest
        $inf = Join-Path $directory "appleagxwddm.inf"
        $dll = Join-Path $directory "vulkan_asahi.dll"
        if (-not (Test-Path -LiteralPath $inf -PathType Leaf) -or
            -not (Test-Path -LiteralPath $dll -PathType Leaf)) {
            continue
        }
        $hash = (Get-FileHash -LiteralPath $dll -Algorithm SHA256).Hash.ToLowerInvariant()
        $enable = $hash -ceq $script:ExpectedHashes["vulkan_asahi.dll"]
        New-ItemProperty -LiteralPath $registryPath -Name $manifest `
            -PropertyType DWord -Value $(if ($enable) { 0 } else { 1 }) `
            -Force | Out-Null
        $readback = [uint32](Get-ItemProperty -LiteralPath $registryPath).$manifest
        if ($readback -ne [uint32]$(if ($enable) { 0 } else { 1 })) {
            throw "Vulkan ICD registry readback failed for $manifest."
        }
        if ($enable) { $exact++ } else { $disabled++ }
    }
    if ($exact -ne 1) {
        throw "Expected exactly one enabled exact AppleAgxWddm Vulkan ICD, found $exact."
    }
    return [pscustomobject]@{ EnabledExact = $exact; DisabledStale = $disabled }
}

function Invoke-PnpUtil {
    param(
        [Parameter(Mandatory = $true)][string[]]$Arguments,
        [int[]]$AllowedExitCodes = @(0)
    )
    $pnputil = Join-Path $env:SystemRoot "System32\pnputil.exe"
    return Invoke-NativeBounded -FilePath $pnputil -Arguments $Arguments `
        -AllowedExitCodes $AllowedExitCodes
}

function Set-StartMode {
    param([ValidateSet(0, 2)][int]$Mode)
    $device = Get-EnumDevice -HardwareId $script:PhysicalHardwareId -RequireWddmBinding
    New-ItemProperty -LiteralPath $device.ClassPath -Name "AgxwStartMode" `
        -PropertyType DWord -Value $Mode -Force | Out-Null
    $readback = [uint32](Get-ItemProperty -LiteralPath $device.ClassPath).AgxwStartMode
    if ($readback -ne [uint32]$Mode) {
        throw "AgxwStartMode write did not verify (wanted $Mode, read $readback)."
    }
    return $device
}

function Assert-NoCommittedFirstResult {
    param([Parameter(Mandatory = $true)]$Device)
    $properties = Get-ItemProperty -LiteralPath $Device.ClassPath
    if ($properties.PSObject.Properties.Name -contains $script:FullResultValidName) {
        $marker = [uint32]$properties.($script:FullResultValidName)
        if ($marker -eq $script:FullResultCommit) {
            throw ("A committed first-result record already exists. Refusing an " +
                   "unobservable FULL retry; use mode 0 and ClearFirstResult first.")
        }
    }
}

function Restart-ExactDevice {
    param([Parameter(Mandatory = $true)]$Device)
    Invoke-PnpUtil -Arguments @("/restart-device", $Device.InstanceId) | Out-Null
}

function Get-U32Le {
    param([byte[]]$Bytes, [int]$Offset)
    return [uint32](
        [uint32]$Bytes[$Offset] -bor
        ([uint32]$Bytes[$Offset + 1] -shl 8) -bor
        ([uint32]$Bytes[$Offset + 2] -shl 16) -bor
        ([uint32]$Bytes[$Offset + 3] -shl 24)
    )
}

function Get-U64Le {
    param([byte[]]$Bytes, [int]$Offset)
    $value = [uint64]0
    for ($i = 0; $i -lt 8; $i++) {
        $value = $value -bor ([uint64]$Bytes[$Offset + $i] -shl (8 * $i))
    }
    return $value
}

function Convert-StatusField {
    param([uint32]$Raw)
    $statusBytes = [BitConverter]::GetBytes($Raw)
    return [pscustomobject]@{
        Hex = "0x{0:X8}" -f $Raw
        Signed = [BitConverter]::ToInt32($statusBytes, 0)
    }
}

function Convert-NtStatusField {
    param([uint32]$Raw)
    $status = Convert-StatusField -Raw $Raw
    $name = switch ($status.Hex) {
        "0x00000000" { "STATUS_SUCCESS" }
        "0x00000103" { "STATUS_PENDING" }
        "0xC00000B5" { "STATUS_IO_TIMEOUT" }
        default { "UNKNOWN_NTSTATUS" }
    }
    return [pscustomobject]@{
        Hex = $status.Hex
        Signed = $status.Signed
        Name = $name
    }
}

function Convert-RtkitResultField {
    param([uint32]$Raw)
    $status = Convert-StatusField -Raw $Raw
    $key = [string]$status.Signed
    if (-not $script:RtkitResultNames.ContainsKey($key)) {
        throw "Firmware trace has unknown RTKit result $($status.Signed) ($($status.Hex))."
    }
    return [pscustomobject]@{
        Hex = $status.Hex
        Signed = $status.Signed
        Name = $script:RtkitResultNames[$key]
    }
}

function Convert-FullStartRecord {
    param([Parameter(Mandatory = $true)][byte[]]$Bytes)

    if ($Bytes.Length -ne 48) {
        throw "FULL-start record is $($Bytes.Length) bytes; ABI requires exactly 48."
    }
    $fields = @()
    for ($offset = 0; $offset -lt 48; $offset += 4) {
        $fields += Get-U32Le -Bytes $Bytes -Offset $offset
    }

    $magic = [uint32]$fields[0]
    $version = [uint32]$fields[1]
    $structSize = [uint32]$fields[2]
    $startMode = [uint32]$fields[3]
    $failedStage = [uint32]$fields[5]
    $acquiredMask = [uint32]$fields[6]
    $stageCount = [uint32]$fields[10]
    $reserved = [uint32]$fields[11]

    if ($magic -ne [uint32]0x46574741 -or $version -ne 1 -or
        $structSize -ne 48 -or $startMode -ne 2 -or $stageCount -ne 9 -or
        $reserved -ne 0) {
        throw ("Invalid FULL-start ABI header: magic=0x{0:X8} version={1} " +
               "size={2} mode={3} stages={4} reserved={5}") -f
            $magic, $version, $structSize, $startMode, $stageCount, $reserved
    }
    if (($acquiredMask -shr 9) -ne 0) {
        throw "FULL-start acquired mask has unknown bits: 0x$('{0:X8}' -f $acquiredMask)"
    }
    if ($failedStage -ne [uint32]::MaxValue -and $failedStage -ge 9) {
        throw "FULL-start failed stage is out of range: $failedStage"
    }

    $owned = @()
    for ($i = 0; $i -lt $script:StageNames.Count; $i++) {
        if (($acquiredMask -band ([uint32]1 -shl $i)) -ne 0) {
            $owned += $script:StageNames[$i]
        }
    }
    $failedStageName = if ($failedStage -eq [uint32]::MaxValue) {
        "none"
    } else {
        $script:StageNames[[int]$failedStage]
    }

    return [pscustomobject]@{
        Committed = $true
        Magic = "AGWF"
        Version = $version
        StructSize = $structSize
        StartMode = $startMode
        OrchestratorStatus = Convert-StatusField ([uint32]$fields[4])
        FailedStage = if ($failedStage -eq [uint32]::MaxValue) { -1 } else { [int]$failedStage }
        FailedStageName = $failedStageName
        AcquiredMask = "0x{0:X8}" -f $acquiredMask
        AcquiredStages = $owned
        BackendStatus = Convert-StatusField ([uint32]$fields[7])
        StartBackendStatus = Convert-StatusField ([uint32]$fields[8])
        ReturnedStatus = Convert-StatusField ([uint32]$fields[9])
        StageCount = $stageCount
        RawHex = ($Bytes | ForEach-Object { "{0:X2}" -f $_ }) -join ""
    }
}

function Convert-FirmwareBootTraceRecord {
    param([Parameter(Mandatory = $true)][byte[]]$Bytes)

    if ($Bytes.Length -ne 112) {
        throw "Firmware boot trace is $($Bytes.Length) bytes; ABI requires exactly 112."
    }

    $magic = Get-U32Le -Bytes $Bytes -Offset 0
    $version = Get-U32Le -Bytes $Bytes -Offset 4
    $structSize = Get-U32Le -Bytes $Bytes -Offset 8
    $valid = Get-U32Le -Bytes $Bytes -Offset 12
    $rtkitRaw = Get-U32Le -Bytes $Bytes -Offset 16
    $platformRaw = Get-U32Le -Bytes $Bytes -Offset 20
    $releaseRaw = Get-U32Le -Bytes $Bytes -Offset 24
    $firmwareFlags = Get-U32Le -Bytes $Bytes -Offset 28
    $bootStep = Get-U32Le -Bytes $Bytes -Offset 32
    $pollAttempts = Get-U32Le -Bytes $Bytes -Offset 36
    $epmapRounds = Get-U32Le -Bytes $Bytes -Offset 40
    $messagesReceived = Get-U32Le -Bytes $Bytes -Offset 44
    $messagesSent = Get-U32Le -Bytes $Bytes -Offset 48
    $helloVersion = Get-U32Le -Bytes $Bytes -Offset 52
    $lastRxEndpoint = Get-U32Le -Bytes $Bytes -Offset 56
    $lastTxEndpoint = Get-U32Le -Bytes $Bytes -Offset 60
    $lastRxPayload = Get-U64Le -Bytes $Bytes -Offset 64
    $lastTxPayload = Get-U64Le -Bytes $Bytes -Offset 72
    $lastSyncRaw = Get-U32Le -Bytes $Bytes -Offset 80
    $syncCalls = Get-U32Le -Bytes $Bytes -Offset 84
    $syncFailures = Get-U32Le -Bytes $Bytes -Offset 88
    $directFallbackMessages = Get-U32Le -Bytes $Bytes -Offset 92
    $rawI2aControl = Get-U32Le -Bytes $Bytes -Offset 96
    $runtimeBooted = Get-U32Le -Bytes $Bytes -Offset 100
    $runtimeCrashed = Get-U32Le -Bytes $Bytes -Offset 104
    $reserved = Get-U32Le -Bytes $Bytes -Offset 108

    if ($magic -ne [uint32]0x54465741 -or $version -ne 1 -or
        $structSize -ne 112 -or $valid -ne 1 -or $reserved -ne 0) {
        throw ("Invalid firmware trace ABI header: magic=0x{0:X8} version={1} " +
               "size={2} valid={3} reserved={4}") -f
            $magic, $version, $structSize, $valid, $reserved
    }
    if ($bootStep -ge [uint32]$script:RtkitBootStepNames.Count) {
        throw "Firmware trace boot step is out of range: $bootStep"
    }
    if (($firmwareFlags -shr $script:FirmwareFlagNames.Count) -ne 0) {
        throw "Firmware trace flags contain unknown bits: 0x$('{0:X8}' -f $firmwareFlags)"
    }
    if ($lastRxEndpoint -gt 255 -or $lastTxEndpoint -gt 255) {
        throw "Firmware trace endpoint is outside the 8-bit RTKit namespace."
    }
    if ($runtimeBooted -gt 1 -or $runtimeCrashed -gt 1) {
        throw "Firmware trace runtime booleans are not canonical 0/1 values."
    }
    if ($syncFailures -gt $syncCalls) {
        throw "Firmware trace has more synchronization failures than calls."
    }

    $activeFirmwareFlags = @()
    for ($i = 0; $i -lt $script:FirmwareFlagNames.Count; $i++) {
        if (($firmwareFlags -band ([uint32]1 -shl $i)) -ne 0) {
            $activeFirmwareFlags += $script:FirmwareFlagNames[$i]
        }
    }

    # m1n1 proxyclient/m1n1/hw/asc.py R_MBOX_CTRL. This is a status
    # register, not a message payload; EMPTY is the authoritative receive gate.
    $i2aEmpty = ($rawI2aControl -band ([uint32]1 -shl 17)) -ne 0
    $i2aFull = ($rawI2aControl -band ([uint32]1 -shl 16)) -ne 0
    $i2aOverflow = ($rawI2aControl -band ([uint32]1 -shl 18)) -ne 0
    $i2aReadPointer = ($rawI2aControl -shr 12) -band 0xf
    $i2aWritePointer = ($rawI2aControl -shr 8) -band 0xf
    $i2aFifoCount = ($rawI2aControl -shr 20) -band 0xf

    return [pscustomobject]@{
        Valid = $true
        Magic = "AWFT"
        Version = $version
        StructSize = $structSize
        RtkitResult = Convert-RtkitResultField -Raw $rtkitRaw
        PlatformStatus = Convert-NtStatusField -Raw $platformRaw
        ReleaseStatus = Convert-NtStatusField -Raw $releaseRaw
        FirmwareFlags = "0x{0:X8}" -f $firmwareFlags
        ActiveFirmwareFlags = $activeFirmwareFlags
        BootStep = $bootStep
        BootStepName = $script:RtkitBootStepNames[[int]$bootStep]
        PollAttempts = $pollAttempts
        EpmapRounds = $epmapRounds
        MessagesReceived = $messagesReceived
        MessagesSent = $messagesSent
        HelloVersion = "0x{0:X8}" -f $helloVersion
        LastRxEndpoint = $lastRxEndpoint
        LastTxEndpoint = $lastTxEndpoint
        LastRxPayload = "0x{0:X16}" -f $lastRxPayload
        LastTxPayload = "0x{0:X16}" -f $lastTxPayload
        LastSyncStatus = Convert-NtStatusField -Raw $lastSyncRaw
        SyncCalls = $syncCalls
        SyncFailures = $syncFailures
        DirectFallbackMessages = $directFallbackMessages
        RawI2aControl = [pscustomobject]@{
            Hex = "0x{0:X8}" -f $rawI2aControl
            Enabled = ($rawI2aControl -band 1) -ne 0
            FifoCount = $i2aFifoCount
            ReadPointer = $i2aReadPointer
            WritePointer = $i2aWritePointer
            Empty = $i2aEmpty
            Full = $i2aFull
            Overflow = $i2aOverflow
            Consumable = -not $i2aEmpty
            Drained = $i2aEmpty -and $i2aFifoCount -eq 0 -and
                $i2aReadPointer -eq $i2aWritePointer
            ReceiveDecision = if ($i2aEmpty) {
                "EMPTY bit set: do not read RECV0/RECV1"
            } else {
                "message pending: read RECV0 then RECV1"
            }
        }
        RuntimeBooted = [bool]$runtimeBooted
        RuntimeCrashed = [bool]$runtimeCrashed
        RawHex = ($Bytes | ForEach-Object { "{0:X2}" -f $_ }) -join ""
    }
}

function Convert-AscCpuControlField {
    param([Parameter(Mandatory = $true)][uint32]$Raw)
    return [pscustomobject]@{
        Hex = "0x{0:X8}" -f $Raw
        StartRequested = ($Raw -band ([uint32]1 -shl 4)) -ne 0
    }
}

function Convert-AscCpuStatusField {
    param([Parameter(Mandatory = $true)][uint32]$Raw)
    return [pscustomobject]@{
        Hex = "0x{0:X8}" -f $Raw
        Running = ($Raw -band ([uint32]1 -shl 0)) -ne 0
        Stopped = ($Raw -band ([uint32]1 -shl 1)) -ne 0
        Idle = ($Raw -band ([uint32]1 -shl 5)) -ne 0
    }
}

function Convert-AscMailboxControlField {
    param([Parameter(Mandatory = $true)][uint32]$Raw)
    $fifoCount = ($Raw -shr 20) -band 0xf
    $readPointer = ($Raw -shr 12) -band 0xf
    $writePointer = ($Raw -shr 8) -band 0xf
    $empty = ($Raw -band ([uint32]1 -shl 17)) -ne 0
    $full = ($Raw -band ([uint32]1 -shl 16)) -ne 0
    return [pscustomobject]@{
        Hex = "0x{0:X8}" -f $Raw
        Enabled = ($Raw -band 1) -ne 0
        FifoCount = $fifoCount
        ReadPointer = $readPointer
        WritePointer = $writePointer
        Empty = $empty
        Full = $full
        Overflow = ($Raw -band ([uint32]1 -shl 18)) -ne 0
        Readable = -not $empty
        Writable = -not $full
        Drained = $empty -and $fifoCount -eq 0 -and
            $readPointer -eq $writePointer
    }
}

function Convert-AgxPmgrField {
    param([Parameter(Mandatory = $true)][uint32]$Raw)
    return [pscustomobject]@{
        Hex = "0x{0:X8}" -f $Raw
        Target = $Raw -band 0xf
        Actual = ($Raw -shr 4) -band 0xf
        Minimum = ($Raw -shr 16) -band 0xf
        Reset = ($Raw -band ([uint32]1 -shl 31)) -ne 0
        AutoEnabled = ($Raw -band ([uint32]1 -shl 28)) -ne 0
        PowerStateReset = ($Raw -band ([uint32]1 -shl 12)) -ne 0
        Busy = ($Raw -band ([uint32]1 -shl 11)) -ne 0
        DeviceDisabled = ($Raw -band ([uint32]1 -shl 10)) -ne 0
        WasClockGated = ($Raw -band ([uint32]1 -shl 9)) -ne 0
        WasPowerGated = ($Raw -band ([uint32]1 -shl 8)) -ne 0
    }
}

function Convert-AscBootTraceRecord {
    param([Parameter(Mandatory = $true)][byte[]]$Bytes)

    if ($Bytes.Length -ne 112) {
        throw "ASC boot trace is $($Bytes.Length) bytes; ABI requires exactly 112."
    }

    $fields = @()
    for ($offset = 0; $offset -lt 112; $offset += 4) {
        $fields += Get-U32Le -Bytes $Bytes -Offset $offset
    }
    $magic = [uint32]$fields[0]
    $version = [uint32]$fields[1]
    $structSize = [uint32]$fields[2]
    $valid = [uint32]$fields[3]
    $sampleFlags = [uint32]$fields[4]
    $reservedHeader = [uint32]$fields[5]
    $reservedTail = [uint32]$fields[27]

    if ($magic -ne [uint32]0x54534141 -or $version -ne 1 -or
        $structSize -ne 112 -or $valid -ne 1 -or
        $reservedHeader -ne 0 -or $reservedTail -ne 0) {
        throw ("Invalid ASC trace ABI header: magic=0x{0:X8} version={1} " +
               "size={2} valid={3} reserved={4}/{5}") -f
            $magic, $version, $structSize, $valid,
            $reservedHeader, $reservedTail
    }
    if ($sampleFlags -eq 0 -or ($sampleFlags -shr 3) -ne 0 -or
        ($sampleFlags -band 1) -eq 0) {
        throw "ASC trace sample flags are invalid: 0x$('{0:X8}' -f $sampleFlags)"
    }
    $postSampled = ($sampleFlags -band 2) -ne 0
    $terminalSampled = ($sampleFlags -band 4) -ne 0
    if ($terminalSampled -and -not $postSampled) {
        throw "ASC terminal sample exists without a post-release sample."
    }
    if (-not $postSampled) {
        $unexpectedPost = @($fields[10], $fields[11], $fields[12],
                            $fields[13], $fields[25]) |
            Where-Object { [uint32]$_ -ne 0 }
        if (@($unexpectedPost).Count -ne 0) {
            throw "ASC post-release fields are nonzero without the sample flag."
        }
    }
    if (-not $terminalSampled) {
        $unexpectedTerminal = @(
            $fields[14], $fields[15], $fields[16], $fields[17],
            $fields[21], $fields[22], $fields[23], $fields[26]
        ) | Where-Object { [uint32]$_ -ne 0 }
        if (@($unexpectedTerminal).Count -ne 0) {
            throw "ASC terminal fields are nonzero without the sample flag."
        }
    }

    $activeSamples = @("pre-release")
    if ($postSampled) { $activeSamples += "post-release" }
    if ($terminalSampled) { $activeSamples += "boot-terminal" }

    $beforeStatus = Convert-AscCpuStatusField -Raw ([uint32]$fields[7])
    $afterStatus = Convert-AscCpuStatusField -Raw ([uint32]$fields[11])
    $terminalStatus = Convert-AscCpuStatusField -Raw ([uint32]$fields[15])
    $terminalControl = Convert-AscCpuControlField -Raw ([uint32]$fields[14])
    $terminalI2a = Convert-AscMailboxControlField -Raw ([uint32]$fields[17])
    $assessment = if (-not $terminalSampled) {
        "RTKit boot terminal was not sampled"
    } elseif ($terminalControl.StartRequested -and -not $terminalStatus.Running) {
        "CPU_CONTROL.START is set but CPU_STATUS.RUNNING is clear"
    } elseif ($terminalStatus.Running -and $terminalI2a.Drained) {
        "CPU_STATUS.RUNNING is set and I2A is empty/drained at terminal"
    } elseif ($terminalStatus.Running -and $terminalI2a.Readable) {
        "CPU_STATUS.RUNNING is set and I2A has a readable message at terminal"
    } else {
        "terminal CPU/mailbox state requires raw-field analysis"
    }

    return [pscustomobject]@{
        Valid = $true
        Magic = "AAST"
        Version = $version
        StructSize = $structSize
        SampleFlags = "0x{0:X8}" -f $sampleFlags
        ActiveSamples = $activeSamples
        PreRelease = [pscustomobject]@{
            CpuControl = Convert-AscCpuControlField -Raw ([uint32]$fields[6])
            CpuStatus = $beforeStatus
            A2iControl = Convert-AscMailboxControlField -Raw ([uint32]$fields[8])
            I2aControl = Convert-AscMailboxControlField -Raw ([uint32]$fields[9])
            PmgrGpx = Convert-AgxPmgrField -Raw ([uint32]$fields[18])
            PmgrAfr = Convert-AgxPmgrField -Raw ([uint32]$fields[19])
            PmgrGfx = Convert-AgxPmgrField -Raw ([uint32]$fields[20])
            SgxPoke = "0x{0:X8}" -f [uint32]$fields[24]
        }
        PostRelease = [pscustomobject]@{
            Sampled = $postSampled
            CpuControl = Convert-AscCpuControlField -Raw ([uint32]$fields[10])
            CpuStatus = $afterStatus
            A2iControl = Convert-AscMailboxControlField -Raw ([uint32]$fields[12])
            I2aControl = Convert-AscMailboxControlField -Raw ([uint32]$fields[13])
            SgxPoke = "0x{0:X8}" -f [uint32]$fields[25]
        }
        BootTerminal = [pscustomobject]@{
            Sampled = $terminalSampled
            CpuControl = $terminalControl
            CpuStatus = $terminalStatus
            A2iControl = Convert-AscMailboxControlField -Raw ([uint32]$fields[16])
            I2aControl = $terminalI2a
            PmgrGpx = Convert-AgxPmgrField -Raw ([uint32]$fields[21])
            PmgrAfr = Convert-AgxPmgrField -Raw ([uint32]$fields[22])
            PmgrGfx = Convert-AgxPmgrField -Raw ([uint32]$fields[23])
            SgxPoke = "0x{0:X8}" -f [uint32]$fields[26]
        }
        Assessment = $assessment
        RawHex = ($Bytes | ForEach-Object { "{0:X2}" -f $_ }) -join ""
    }
}

function Convert-HexToBytes {
    param([Parameter(Mandatory = $true)][string]$Hex)
    $clean = $Hex -replace '(?i)0x', '' -replace '[\s,:-]', ''
    if ($clean -notmatch '^[0-9a-fA-F]+$' -or ($clean.Length % 2) -ne 0) {
        throw "TelemetryHex must contain only hexadecimal bytes and separators."
    }
    $bytes = New-Object byte[] ($clean.Length / 2)
    for ($i = 0; $i -lt $bytes.Length; $i++) {
        $bytes[$i] = [Convert]::ToByte($clean.Substring($i * 2, 2), 16)
    }
    return $bytes
}

function Read-CommittedFullStartResult {
    $device = Get-EnumDevice -HardwareId $script:PhysicalHardwareId -RequireWddmBinding
    $values = Get-ItemProperty -LiteralPath $device.ClassPath
    if ($values.PSObject.Properties.Name -notcontains $script:FullResultValidName) {
        throw "No FULL-start valid marker exists."
    }
    $marker = [uint32]$values.($script:FullResultValidName)
    if ($marker -ne $script:FullResultCommit) {
        throw "FULL-start record is not committed (marker 0x$('{0:X8}' -f $marker)); ignoring binary."
    }
    if ($values.PSObject.Properties.Name -notcontains $script:FullResultName) {
        throw "Committed marker exists but FULL-start binary is absent."
    }
    return Convert-FullStartRecord -Bytes ([byte[]]$values.($script:FullResultName))
}

function Read-FirmwareBootTrace {
    $device = Get-EnumDevice -HardwareId $script:PhysicalHardwareId -RequireWddmBinding
    $values = Get-ItemProperty -LiteralPath $device.ClassPath
    if ($values.PSObject.Properties.Name -notcontains $script:FirmwareBootTraceName) {
        throw "No firmware boot trace exists."
    }
    # The record carries its own valid-last word at offset 12. The kernel only
    # persists it after boot/rollback freezes the trace and then flushes the key.
    return Convert-FirmwareBootTraceRecord -Bytes (
        [byte[]]$values.($script:FirmwareBootTraceName))
}

function Read-AscBootTrace {
    $device = Get-EnumDevice -HardwareId $script:PhysicalHardwareId -RequireWddmBinding
    $values = Get-ItemProperty -LiteralPath $device.ClassPath
    if ($values.PSObject.Properties.Name -notcontains $script:AscBootTraceName) {
        throw "No ASC boot trace exists."
    }
    # Like AWFT, AAST has an internal valid-last word and is persisted only at
    # PASSIVE_LEVEL after the outer hardware transaction/rollback returns.
    return Convert-AscBootTraceRecord -Bytes (
        [byte[]]$values.($script:AscBootTraceName))
}

function Get-Status {
    $device = Get-EnumDevice -HardwareId $script:PhysicalHardwareId
    $mode = $null
    $driverVersion = $null
    $infPath = $null
    $marker = $null
    if ($null -ne $device.ClassProperties) {
        $p = $device.ClassProperties
        if ($p.PSObject.Properties.Name -contains "AgxwStartMode") {
            $mode = [uint32]$p.AgxwStartMode
        }
        if ($p.PSObject.Properties.Name -contains "DriverVersion") {
            $driverVersion = [string]$p.DriverVersion
        }
        if ($p.PSObject.Properties.Name -contains "InfPath") {
            $infPath = [string]$p.InfPath
        }
        if ($p.PSObject.Properties.Name -contains $script:FullResultValidName) {
            $marker = "0x{0:X8}" -f [uint32]$p.($script:FullResultValidName)
        }
    }
    return [pscustomobject]@{
        HardwareId = $device.HardwareId
        InstanceId = $device.InstanceId
        Service = $device.Service
        DriverClassKey = $device.DriverRelative
        DriverVersion = $driverVersion
        InfPath = $infPath
        StartMode = $mode
        FirstResultValidMarker = $marker
        Ntas0023BindingSnapshot = @(Get-LegacyBindingSnapshot)
    }
}

function Clear-FirstResult {
    $device = Get-EnumDevice -HardwareId $script:PhysicalHardwareId -RequireWddmBinding
    $properties = Get-ItemProperty -LiteralPath $device.ClassPath
    $mode = if ($properties.PSObject.Properties.Name -contains "AgxwStartMode") {
        [uint32]$properties.AgxwStartMode
    } else { [uint32]0 }
    if ($mode -ne 0) {
        throw "Refusing to clear first-result evidence while AgxwStartMode is $mode; set mode 0 first."
    }
    foreach ($name in @($script:FullResultName, $script:FullResultValidName,
                        $script:FirmwareBootTraceName,
                        $script:AscBootTraceName)) {
        Remove-ItemProperty -LiteralPath $device.ClassPath -Name $name -ErrorAction SilentlyContinue
    }
    $after = Get-ItemProperty -LiteralPath $device.ClassPath
    foreach ($name in @($script:FullResultName, $script:FullResultValidName,
                        $script:FirmwareBootTraceName,
                        $script:AscBootTraceName)) {
        if ($after.PSObject.Properties.Name -contains $name) {
            throw "Failed to remove telemetry value $name."
        }
    }
    return [pscustomobject]@{ InstanceId = $device.InstanceId; StartMode = 0; FirstResultCleared = $true }
}

function Emit-Result {
    param($Result)
    if ($Json) {
        $Result | ConvertTo-Json -Depth 8 -Compress
    } else {
        $Result
    }
}

function Wait-CommittedFirstResult {
    param($Device)

    # pnputil can report a successful restart before dxgkrnl has invoked the
    # display miniport's StartDevice callback.  Restoring mode 0 immediately
    # raced that callback on the live 0.1.9 run, so it consumed mode 0 and no
    # FULL telemetry existed. Wait only for the valid-last marker written by
    # StartDevice; the deadline is short, absolute, and polled at 100 ms.
    $timer = [System.Diagnostics.Stopwatch]::StartNew()
    do {
        $properties = Get-ItemProperty -LiteralPath $Device.ClassPath
        if ($properties.PSObject.Properties.Name -contains
                $script:FullResultValidName) {
            $marker = [uint32]$properties.($script:FullResultValidName)
            if ($marker -eq $script:FullResultCommit) {
                return
            }
        }
        if ($timer.ElapsedMilliseconds -ge 5000) {
            break
        }
        [System.Threading.Thread]::Sleep(100)
    } while ($true)
    throw "Timed out waiting for StartDevice's committed FULL-start result."
}

try {
    $result = switch ($Action) {
        "VerifyPackage" {
            Test-Package
        }
        "StagePackage" {
            Assert-Administrator
            $verified = Test-Package
            # Deliberately no /install: this action only adds the exact package
            # to DriverStore and cannot rebind either NTAS0024 or NTAS0023.
            Invoke-PnpUtil -Arguments @(
                "/add-driver", (Join-Path $verified.PackageDirectory "AppleAgxWddm.inf")
            ) -AllowedExitCodes @(0, 259, 3010) | Out-Null
            [pscustomobject]@{ Staged = $true; Installed = $false; Package = $verified }
        }
        "InstallNtas0024" {
            Assert-Administrator
            $verified = Test-Package
            Assert-NoRootProbeDevice
            Get-EnumDevice -HardwareId $script:PhysicalHardwareId | Out-Null
            $legacyBefore = @(Get-LegacyBindingSnapshot)
            # /install can only match the two model IDs verified above. The
            # root probe is required absent, leaving NTAS0024 as the sole match.
            Invoke-PnpUtil -Arguments @(
                "/add-driver", (Join-Path $verified.PackageDirectory "AppleAgxWddm.inf"), "/install"
            ) -AllowedExitCodes @(0, 259, 3010) | Out-Null
            $legacyAfter = @(Get-LegacyBindingSnapshot)
            if (($legacyBefore -join "`n") -cne ($legacyAfter -join "`n")) {
                throw "$($script:LegacyHardwareId) binding changed unexpectedly."
            }
            $device = Get-EnumDevice -HardwareId $script:PhysicalHardwareId -RequireWddmBinding
            $vulkanIcd = Set-ExactVulkanIcdRegistration
            [pscustomobject]@{
                Installed = $true
                InstanceId = $device.InstanceId
                DriverClassKey = $device.DriverRelative
                DriverVersion = $device.ClassProperties.DriverVersion
                Ntas0023Unchanged = $true
                VulkanIcdEnabledExact = $vulkanIcd.EnabledExact
                VulkanIcdDisabledStale = $vulkanIcd.DisabledStale
            }
        }
        "Status" {
            Get-Status
        }
        "SetMode0" {
            Assert-Administrator
            $device = Set-StartMode -Mode 0
            [pscustomobject]@{ InstanceId = $device.InstanceId; StartMode = 0; Restarted = $false }
        }
        "SetMode0AndRestart" {
            Assert-Administrator
            $device = Set-StartMode -Mode 0
            Restart-ExactDevice -Device $device
            [pscustomobject]@{ InstanceId = $device.InstanceId; StartMode = 0; Restarted = $true }
        }
        "ClearFirstResult" {
            Assert-Administrator
            Clear-FirstResult
        }
        "SetMode2AndRestart" {
            Assert-Administrator
            $device = Get-EnumDevice -HardwareId $script:PhysicalHardwareId -RequireWddmBinding
            Assert-NoCommittedFirstResult -Device $device
            $device = Set-StartMode -Mode 2
            $restartFailure = $null
            try {
                Restart-ExactDevice -Device $device
                Wait-CommittedFirstResult -Device $device
            } catch {
                $restartFailure = $_
            } finally {
                # The loaded adapter already consumed mode 2. Restore the next
                # PnP start to fail-closed mode 0 without stopping this attempt.
                Set-StartMode -Mode 0 | Out-Null
            }
            if ($null -ne $restartFailure) {
                throw $restartFailure
            }
            [pscustomobject]@{
                InstanceId = $device.InstanceId
                AttemptedStartMode = 2
                NextStartMode = 0
                Restarted = $true
                FirstResultWasPreserved = $true
                DecodeCommand = ".\manage-apple-agx-wddm-full.ps1 -Action DecodeFirstResult"
            }
        }
        "DecodeFirstResult" {
            Read-CommittedFullStartResult
        }
        "DecodeFirmwareBootTrace" {
            if ([string]::IsNullOrWhiteSpace($TelemetryHex)) {
                Read-FirmwareBootTrace
            } else {
                Convert-FirmwareBootTraceRecord -Bytes (
                    Convert-HexToBytes -Hex $TelemetryHex)
            }
        }
        "DecodeAscBootTrace" {
            if ([string]::IsNullOrWhiteSpace($TelemetryHex)) {
                Read-AscBootTrace
            } else {
                Convert-AscBootTraceRecord -Bytes (
                    Convert-HexToBytes -Hex $TelemetryHex)
            }
        }
        "DecodeHex" {
            if ([string]::IsNullOrWhiteSpace($TelemetryHex)) {
                throw "DecodeHex requires -TelemetryHex."
            }
            Convert-FullStartRecord -Bytes (Convert-HexToBytes -Hex $TelemetryHex)
        }
    }
    Emit-Result -Result $result
} catch {
    Write-Error $_.Exception.Message
    exit 1
}
