[CmdletBinding()]
param(
    [string]$BinDir = $PSScriptRoot,
    [string]$OutDir = "",
    [ValidateRange(1, 1000)]
    [int]$RepeatCount = 12,
    [ValidateRange(120, 1000000)]
    [int]$LongFrames = 1200,
    [ValidateRange(5, 600)]
    [int]$TimeoutSeconds = 45,
    [ValidateRange(10, 3600)]
    [int]$LongTimeoutSeconds = 180,
    [string]$Candidate = "0.13.0.83",
    [string]$SubmitQueryPath = "",
    [string]$IcdPath = "",
    [string]$VulkanInfoPath = "",
    [string]$DeqpPath = "",
    [string]$DeqpCase = "dEQP-VK.api.smoke.*",
    [switch]$RequireVulkanInfo,
    [switch]$RequireCts,
    [switch]$SkipWindowed,
    [switch]$PlanOnly
)

# Autonomous Vulkan validation for the current AGX candidate. The historical
# filename is retained because deployed automation already refers to it. This script
# is intentionally read-only with respect to the driver and registry: AGCF and
# AGAF may be the only surviving evidence after device loss, so it never clears
# or rewrites them. Run it from an interactive desktop session for WSI proof;
# -SkipWindowed leaves the compute/offscreen half usable over session-0 SSH.

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$script:Results = New-Object System.Collections.Generic.List[object]
$script:HealthSnapshots = New-Object System.Collections.Generic.List[object]
$script:Sequence = 0
$script:RequiredFailures = 0
$script:LogPath = $null
$script:OnWindows = [Environment]::OSVersion.Platform -eq "Win32NT"
$script:BaselineAgcfSha = $null
$script:BaselineAgafSha = $null
$script:CurrentSessionId = [Diagnostics.Process]::GetCurrentProcess().SessionId
$script:ActiveConsoleSessionId = $null
$script:RunWindowed = -not [bool]$SkipWindowed
$script:WindowedSkipReason = if ($SkipWindowed) { "-SkipWindowed" } else { "" }

function Write-SuiteLog {
    param([string]$Message)
    $line = "[{0:O}] {1}" -f (Get-Date), $Message
    Write-Host $line
    if ($script:LogPath) {
        Add-Content -LiteralPath $script:LogPath -Value $line -Encoding UTF8
    }
}

function ConvertTo-SafeName {
    param([string]$Name)
    return ($Name -replace '[^A-Za-z0-9_.-]', '_')
}

function ConvertTo-ArgumentText {
    param([string]$Argument)
    if ($Argument -notmatch '[\s"]') {
        return $Argument
    }
    return '"' + ($Argument -replace '(\\*)"', '$1$1\"' -replace '(\\+)$', '$1$1') + '"'
}

function Add-Result {
    param(
        [string]$Batch,
        [string]$Name,
        [string]$Status,
        [bool]$Required,
        [Nullable[int]]$ExitCode,
        [double]$DurationSeconds,
        [string]$Command,
        [string]$Stdout,
        [string]$Stderr,
        [string]$Note
    )
    $result = [pscustomobject]@{
        sequence = $script:Sequence
        batch = $Batch
        name = $Name
        status = $Status
        required = $Required
        exit_code = $ExitCode
        duration_seconds = [Math]::Round($DurationSeconds, 3)
        command = $Command
        stdout = $Stdout
        stderr = $Stderr
        note = $Note
    }
    $script:Sequence++
    $script:Results.Add($result)
    if ($Required -and $Status -eq "FAIL") {
        $script:RequiredFailures++
    }
    return $result
}

function Resolve-Asset {
    param(
        [string]$ExplicitPath,
        [string]$Name,
        [string]$Pattern = ""
    )
    if ($ExplicitPath) {
        if (Test-Path -LiteralPath $ExplicitPath -PathType Leaf) {
            return (Resolve-Path -LiteralPath $ExplicitPath).Path
        }
        return $null
    }

    $candidates = @(
        (Join-Path $BinDir $Name),
        (Join-Path (Join-Path $BinDir "bin") $Name),
        (Join-Path (Join-Path $BinDir "tools") $Name),
        (Join-Path $PSScriptRoot $Name),
        (Join-Path (Join-Path $PSScriptRoot "..\vkprobe") $Name)
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return (Resolve-Path -LiteralPath $candidate).Path
        }
    }

    if ($Pattern -and (Test-Path -LiteralPath $BinDir -PathType Container)) {
        $match = Get-ChildItem -LiteralPath $BinDir -Filter $Pattern -File `
            -Recurse -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTimeUtc -Descending |
            Select-Object -First 1
        if ($match) {
            return $match.FullName
        }
    }
    return $null
}

function Invoke-TestCase {
    param(
        [string]$Batch,
        [string]$Name,
        [string]$FilePath,
        [string[]]$Arguments = @(),
        [bool]$Required = $true,
        [int]$CaseTimeoutSeconds = $TimeoutSeconds
    )

    $safe = ConvertTo-SafeName ("{0:d3}-{1}-{2}" -f $script:Sequence, $Batch, $Name)
    $stdout = Join-Path $OutDir ($safe + ".stdout.txt")
    $stderr = Join-Path $OutDir ($safe + ".stderr.txt")
    $argText = @($Arguments | ForEach-Object { ConvertTo-ArgumentText $_ })
    $command = if ($FilePath) {
        '& "{0}" {1}' -f $FilePath, ($argText -join ' ')
    } else {
        "(missing executable)"
    }

    if (-not $FilePath -or -not (Test-Path -LiteralPath $FilePath -PathType Leaf)) {
        $status = if ($Required) { "FAIL" } else { "SKIP" }
        Write-SuiteLog "$status $Batch/${Name}: executable not found"
        return Add-Result $Batch $Name $status $Required $null 0 $command `
            $stdout $stderr "executable not found"
    }

    if ($PlanOnly) {
        Write-SuiteLog "PLAN $Batch/${Name}: $command"
        return Add-Result $Batch $Name "PLAN" $Required $null 0 $command `
            $stdout $stderr "not executed (-PlanOnly)"
    }

    Write-SuiteLog "RUN $Batch/$Name (timeout ${CaseTimeoutSeconds}s): $command"
    $started = Get-Date
    $process = $null
    try {
        $startParameters = @{
            FilePath = $FilePath
            NoNewWindow = $true
            PassThru = $true
            RedirectStandardOutput = $stdout
            RedirectStandardError = $stderr
        }
        if ($argText.Count -ne 0) {
            $startParameters.ArgumentList = $argText
        }
        $process = Start-Process @startParameters
    } catch {
        $duration = ((Get-Date) - $started).TotalSeconds
        Set-Content -LiteralPath $stderr -Value $_.Exception.ToString() -Encoding UTF8
        Write-SuiteLog "FAIL $Batch/${Name}: Start-Process failed"
        return Add-Result $Batch $Name "FAIL" $Required $null $duration `
            $command $stdout $stderr "Start-Process: $($_.Exception.Message)"
    }

    $deadline = $started.AddSeconds($CaseTimeoutSeconds)
    while (-not $process.HasExited -and (Get-Date) -lt $deadline) {
        # Deliberately sub-second: the bring-up loop must never disappear into
        # a long sleep, and every native process has an absolute deadline.
        Start-Sleep -Milliseconds 250
        $process.Refresh()
    }

    $timedOut = -not $process.HasExited
    if ($timedOut) {
        Write-SuiteLog "TIMEOUT $Batch/$Name; terminating pid $($process.Id)"
        $taskkill = Join-Path $env:SystemRoot "System32\taskkill.exe"
        if (Test-Path -LiteralPath $taskkill) {
            & $taskkill /PID $process.Id /T /F 2>&1 |
                Add-Content -LiteralPath $stderr -Encoding UTF8
        } else {
            $process.Kill()
        }
        $killDeadline = (Get-Date).AddSeconds(5)
        while (-not $process.HasExited -and (Get-Date) -lt $killDeadline) {
            Start-Sleep -Milliseconds 250
            $process.Refresh()
        }
    }

    if ($process.HasExited) {
        # HasExited is already true, so this only flushes redirected streams.
        $process.WaitForExit()
    }
    $duration = ((Get-Date) - $started).TotalSeconds
    # Casting zero directly to Nullable[int] in Windows PowerShell 5.1 yields
    # an empty nullable, which made successful processes look like "exit " and
    # fail the suite. Preserve a concrete Int32 here; Add-Result's nullable
    # parameter boxes it correctly.
    $exitCode = if ($process.HasExited) { [int]$process.ExitCode } else { $null }
    # Exit status is necessary but not sufficient for a bring-up oracle.  A
    # stale vkcube binary once printed a definitive pixel-validation FAIL but
    # returned zero (and another build faulted during cleanup after printing
    # it).  Preserve the program's semantic verdict independently of either
    # failure mode, and apply the rule to both redirected streams.
    $semanticFailure = $null
    foreach ($outputPath in @($stdout, $stderr)) {
        if (-not (Test-Path -LiteralPath $outputPath)) { continue }
        $marker = Select-String -LiteralPath $outputPath `
            -Pattern '^\s*FAIL:|DRM_IOCTL_.+ failed:|Assertion failed:' |
            Select-Object -First 1
        if ($null -ne $marker) {
            $semanticFailure = $marker.Line.Trim()
            break
        }
    }
    # A matching WTS session is the outer gate; vkcube's own Win32 probe is
    # the inner proof that its inherited window station is actually WinSta0.
    # This rejects a service/default desktop masquerading as a WSI pass.
    $windowedCase = $Batch -in @("process-lifetime", "cube120", "long-present") -and
        $Name -ne "submit-health"
    if ($null -eq $semanticFailure -and $windowedCase) {
        $presentable = Select-String -LiteralPath @($stdout, $stderr) `
            -Pattern 'INTERACTIVE \(presentable\)' -ErrorAction SilentlyContinue |
            Select-Object -First 1
        if ($null -eq $presentable) {
            $semanticFailure =
                "missing vkcube WinSta0 INTERACTIVE (presentable) proof"
        }
    }
    # Exit zero and a presentable desktop are still insufficient for a frame
    # test: an early queue-create assertion in one bring-up build returned
    # zero after printing only the surface preamble. Require the exact frame
    # count requested by this case before calling it a presentation pass.
    if ($null -eq $semanticFailure -and $windowedCase) {
        $framesIndex = [Array]::IndexOf($Arguments, "--frames")
        if ($framesIndex -ge 0 -and $framesIndex + 1 -lt $Arguments.Count) {
            $expectedFrames = [int]$Arguments[$framesIndex + 1]
            $framePattern = "frames rendered:\s+{0}\b" -f $expectedFrames
            $frameProof = Select-String -LiteralPath @($stdout, $stderr) `
                -Pattern $framePattern -ErrorAction SilentlyContinue |
                Select-Object -First 1
            if ($null -eq $frameProof) {
                $semanticFailure =
                    "missing exact frames-rendered proof for $expectedFrames frames"
            }
        }
    }
    $status = if (-not $timedOut -and $exitCode -eq 0 -and
                  $null -eq $semanticFailure) { "PASS" } else { "FAIL" }
    if ($timedOut) {
        $note = "timeout after ${CaseTimeoutSeconds}s"
    } elseif ($null -ne $semanticFailure) {
        $note = "semantic failure: $semanticFailure (exit $exitCode)"
    } else {
        $note = "exit $exitCode"
    }
    Write-SuiteLog "$status $Batch/${Name}: $note"
    return Add-Result $Batch $Name $status $Required $exitCode $duration `
        $command $stdout $stderr $note
}

function Get-U32 {
    param([byte[]]$Bytes, [int]$Offset)
    if ($Bytes.Length -lt $Offset + 4) { return $null }
    return [BitConverter]::ToUInt32($Bytes, $Offset)
}

function Get-I32 {
    param([byte[]]$Bytes, [int]$Offset)
    if ($Bytes.Length -lt $Offset + 4) { return $null }
    return [BitConverter]::ToInt32($Bytes, $Offset)
}

function Get-U64Hex {
    param([byte[]]$Bytes, [int]$Offset)
    if ($Bytes.Length -lt $Offset + 8) { return $null }
    return "0x{0:x16}" -f [BitConverter]::ToUInt64($Bytes, $Offset)
}

function Get-BytesSha256 {
    param([byte[]]$Bytes)
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        return -join ($sha.ComputeHash($Bytes) | ForEach-Object { $_.ToString("x2") })
    } finally {
        $sha.Dispose()
    }
}

function Resolve-DriverSoftwareKey {
    $enumPath = "Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\ACPI\NTAS0023\0"
    try {
        $driver = (Get-ItemProperty -LiteralPath $enumPath -Name Driver `
            -ErrorAction Stop).Driver
        if (-not $driver) { return $null }
        return "Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Class\$driver"
    } catch {
        Write-SuiteLog "WARN driver software key lookup failed: $($_.Exception.Message)"
        return $null
    }
}

function Get-ActiveConsoleSessionId {
    if (-not $script:OnWindows) { return $null }
    if (-not ("Aurora.Native.ConsoleSession" -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
namespace Aurora.Native {
    public static class ConsoleSession {
        [DllImport("kernel32.dll")]
        public static extern UInt32 WTSGetActiveConsoleSessionId();
    }
}
'@
    }
    $session = [Aurora.Native.ConsoleSession]::WTSGetActiveConsoleSessionId()
    if ($session -eq [UInt32]::MaxValue) { return $null }
    return [int]$session
}

function Read-TelemetryValue {
    param([string]$KeyPath, [string]$ValueName)
    $record = [ordered]@{
        name = $ValueName
        present = $false
        byte_count = 0
        sha256 = $null
        raw_hex = $null
    }
    if (-not $KeyPath) { return [pscustomobject]$record }
    try {
        $key = Get-Item -LiteralPath $KeyPath -ErrorAction Stop
        $bytes = $key.GetValue(
            $ValueName, $null,
            [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        if ($bytes -isnot [byte[]]) { return [pscustomobject]$record }
        $record.present = $true
        $record.byte_count = $bytes.Length
        $record.sha256 = Get-BytesSha256 $bytes
        $record.raw_hex = -join ($bytes | ForEach-Object { $_.ToString("x2") })

        if ($ValueName -eq "AppleAgxGpuLastCompletionFailureV1" -and
            $bytes.Length -ge 104) {
            $record.signature = "0x{0:x8}" -f (Get-U32 $bytes 16)
            $record.version = Get-U32 $bytes 20
            $record.size = Get-U32 $bytes 24
            $record.poison_reason = Get-U32 $bytes 28
            $record.poison_status = "0x{0:x8}" -f (Get-U32 $bytes 32)
            $record.poison_rc = Get-I32 $bytes 36
            $record.terminal_kind = Get-U32 $bytes 40
            $record.fault_info = Get-U64Hex $bytes 0
            $record.fault_address = Get-U64Hex $bytes 8
            $record.recovery_status = "0x{0:x8}" -f (Get-U32 $bytes 72)
            $record.dispatcher_status = "0x{0:x8}" -f (Get-U32 $bytes 84)
            $record.boundary_status = "0x{0:x8}" -f (Get-U32 $bytes 88)
            $record.generation = Get-U32 $bytes 96
            $record.valid = Get-U32 $bytes 100
        } elseif ($ValueName -eq "AppleAgxGpuLastCompletionApplyFailureV1" -and
                  $bytes.Length -ge 236) {
            $record.signature = "0x{0:x8}" -f (Get-U32 $bytes 32)
            $record.version = Get-U32 $bytes 36
            $record.size = Get-U32 $bytes 40
            $record.failure_stage = Get-U32 $bytes 44
            $record.failure_rc = Get-I32 $bytes 48
            $record.owner_failure_reason = Get-U32 $bytes 52
            $record.action_token = Get-U64Hex $bytes 0
            $record.action_queue_id = Get-U32 $bytes 56
            $record.action_queue_generation = Get-U32 $bytes 60
            $record.generation = Get-U32 $bytes 228
            $record.valid = Get-U32 $bytes 232
        }
    } catch {
        $record.error = $_.Exception.Message
    }
    return [pscustomobject]$record
}

function Save-HealthSnapshot {
    param([string]$Batch)
    $safeBatch = ConvertTo-SafeName $Batch
    $snapshotPath = Join-Path $OutDir ("health-{0:d3}-{1}.json" -f $script:Sequence, $safeBatch)
    $keyPath = if ($script:OnWindows -and -not $PlanOnly) {
        Resolve-DriverSoftwareKey
    } else {
        $null
    }
    $driver = $null
    if ($keyPath) {
        try {
            $driver = Get-ItemProperty -LiteralPath $keyPath -ErrorAction Stop |
                Select-Object DriverVersion, DriverDate, InfPath, ProviderName
        } catch {
            $driver = [pscustomobject]@{ error = $_.Exception.Message }
        }
    }
    $agcf = if ($keyPath) {
        Read-TelemetryValue $keyPath "AppleAgxGpuLastCompletionFailureV1"
    } else { $null }
    $agaf = if ($keyPath) {
        Read-TelemetryValue $keyPath "AppleAgxGpuLastCompletionApplyFailureV1"
    } else { $null }
    $snapshot = [ordered]@{
        timestamp = (Get-Date).ToString("O")
        batch = $Batch
        driver_key = $keyPath
        driver = $driver
        agcf = $agcf
        agaf = $agaf
    }
    $snapshot | ConvertTo-Json -Depth 8 |
        Set-Content -LiteralPath $snapshotPath -Encoding UTF8
    Write-SuiteLog "SNAPSHOT ${Batch}: $snapshotPath"

    $agcfSha = if ($agcf -and $agcf.present) { $agcf.sha256 } else { $null }
    $agafSha = if ($agaf -and $agaf.present) { $agaf.sha256 } else { $null }
    if ($Batch -eq "baseline") {
        $script:BaselineAgcfSha = $agcfSha
        $script:BaselineAgafSha = $agafSha
    }
    $changed = $Batch -ne "baseline" -and
        ($agcfSha -ne $script:BaselineAgcfSha -or
         $agafSha -ne $script:BaselineAgafSha)
    $script:HealthSnapshots.Add([pscustomobject]@{
        batch = $Batch
        path = $snapshotPath
        agcf_sha256 = $agcfSha
        agaf_sha256 = $agafSha
        changed_from_baseline = $changed
    })
    if ($Batch -ne "baseline") {
        $telemetryStatus = if ($PlanOnly) { "PLAN" } elseif ($changed) { "FAIL" } else { "PASS" }
        $telemetryNote = if ($changed) {
            "AGCF/AGAF changed from the pre-test baseline"
        } else {
            "AGCF/AGAF unchanged from baseline (an existing value may be stale)"
        }
        [void](Add-Result $Batch "completion-telemetry-unchanged" `
            $telemetryStatus $true $null 0 "read AGCF/AGAF" $snapshotPath "" `
            $telemetryNote)
    }

    $health = Invoke-TestCase $Batch "submit-health" $script:SubmitQuery @() `
        (-not $PlanOnly) $TimeoutSeconds
    return [pscustomobject]@{ telemetry = $snapshot; submit = $health }
}

function Invoke-BatchHealth {
    param([string]$Name)
    Write-SuiteLog "==== health after $Name ===="
    [void](Save-HealthSnapshot $Name)
}

if (-not $script:OnWindows -and -not $PlanOnly) {
    throw "This harness executes Windows ARM64 binaries; use -PlanOnly for host validation."
}
if ($script:OnWindows -and -not $PlanOnly) {
    $script:ActiveConsoleSessionId = Get-ActiveConsoleSessionId
}

$BinDir = [IO.Path]::GetFullPath($BinDir)
if (-not $OutDir) {
    $stamp = Get-Date -Format "yyyyMMdd-HHmmss"
    $OutDir = Join-Path $BinDir "vulkan-validation-$stamp"
}
$OutDir = [IO.Path]::GetFullPath($OutDir)
New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
$script:LogPath = Join-Path $OutDir "suite.log"
Set-Content -LiteralPath $script:LogPath -Value "" -Encoding UTF8

$vkprobe = Resolve-Asset "" "vkprobe-arm64.exe"
$icdprobe = Resolve-Asset "" "icdprobe-arm64.exe"
$vkcompute = Resolve-Asset "" "vkcompute-arm64.exe"
$vkcube = Resolve-Asset "" "vkcube-arm64.exe"
$script:SubmitQuery = Resolve-Asset $SubmitQueryPath "agx-submit-query.exe" `
    "agx-submit-query*.exe"
$resolvedIcd = Resolve-Asset $IcdPath "vulkan_asahi.dll"
$resolvedVulkanInfo = Resolve-Asset $VulkanInfoPath "vulkaninfo.exe"
$resolvedDeqp = Resolve-Asset $DeqpPath "deqp-vk.exe"

Write-SuiteLog "Aurora Vulkan $Candidate validation"
Write-SuiteLog "bin=$BinDir out=$OutDir session=$($script:CurrentSessionId) active_console=$($script:ActiveConsoleSessionId) user=$([Environment]::UserName)"
Write-SuiteLog "repeat=$RepeatCount long_frames=$LongFrames timeout=$TimeoutSeconds long_timeout=$LongTimeoutSeconds"

$assets = [ordered]@{
    vkprobe = $vkprobe
    icdprobe = $icdprobe
    vkcompute = $vkcompute
    vkcube = $vkcube
    submit_query = $script:SubmitQuery
    icd = $resolvedIcd
    vulkaninfo = $resolvedVulkanInfo
    deqp = $resolvedDeqp
}
$assetRecords = @()
foreach ($entry in $assets.GetEnumerator()) {
    $hash = $null
    if ($entry.Value -and (Test-Path -LiteralPath $entry.Value -PathType Leaf)) {
        $hash = (Get-FileHash -LiteralPath $entry.Value -Algorithm SHA256).Hash.ToLowerInvariant()
    }
    $assetRecords += [pscustomobject]@{ name = $entry.Key; path = $entry.Value; sha256 = $hash }
    Write-SuiteLog ("ASSET {0}: {1} {2}" -f $entry.Key, $entry.Value, $hash)
}
$assetRecords | ConvertTo-Json -Depth 4 |
    Set-Content -LiteralPath (Join-Path $OutDir "assets.json") -Encoding UTF8

# A nonzero session is not enough: RDP and service-created sessions can both
# be nonzero without being the physical console. WSI/DXVK evidence is accepted
# only when this process is in the session currently attached to the console.
# SSH/OpenSSH normally runs in session 0; continue the headless ladder there,
# but fail the full suite and never launch windowed cases.
if ($script:RunWindowed -and $PlanOnly) {
    [void](Add-Result "precondition" "interactive-console-session" "PLAN" `
        $true $null 0 "compare process session with WTS active console" "" "" `
        "runtime check: current session must equal active console and not be 0")
} elseif ($script:RunWindowed) {
    $consoleMatch = $null -ne $script:ActiveConsoleSessionId -and
        $script:CurrentSessionId -ne 0 -and
        $script:CurrentSessionId -eq $script:ActiveConsoleSessionId
    if ($consoleMatch) {
        [void](Add-Result "precondition" "interactive-console-session" "PASS" `
            $true 0 0 "compare process session with WTS active console" "" "" `
            "running in physical console session $($script:CurrentSessionId)")
    } else {
        $script:RunWindowed = $false
        $script:WindowedSkipReason =
            "not physical console: current=$($script:CurrentSessionId) active=$($script:ActiveConsoleSessionId)"
        [void](Add-Result "precondition" "interactive-console-session" "FAIL" `
            $true $null 0 "compare process session with WTS active console" "" "" `
            $script:WindowedSkipReason)
        Write-SuiteLog "REFUSE WSI proof: $($script:WindowedSkipReason)"
    }
}

Write-SuiteLog "==== pre-test baseline health ===="
Invoke-BatchHealth "baseline"

Write-SuiteLog "==== batch capability ===="
$vkprobeResult = Invoke-TestCase "capability" "vkprobe" $vkprobe @() $true $TimeoutSeconds
if ($PlanOnly) {
    [void](Add-Result "capability" "vulkan-1.4-advertised" "PLAN" $true `
        $null 0 "parse vkprobe apiVersion" "" "" "requires apiVersion >= 1.4")
} elseif ($vkprobeResult.status -eq "PASS") {
    $probeText = Get-Content -LiteralPath $vkprobeResult.stdout -Raw
    $versions = [regex]::Matches($probeText, 'apiVersion\s*:\s*(\d+)\.(\d+)\.(\d+)')
    $has14 = $false
    foreach ($version in $versions) {
        $major = [int]$version.Groups[1].Value
        $minor = [int]$version.Groups[2].Value
        if ($major -gt 1 -or ($major -eq 1 -and $minor -ge 4)) { $has14 = $true }
    }
    $status = if ($has14) { "PASS" } else { "FAIL" }
    [void](Add-Result "capability" "vulkan-1.4-advertised" $status $true `
        $null 0 "parse vkprobe apiVersion" $vkprobeResult.stdout "" `
        "requires at least one physical device advertising Vulkan 1.4")
} else {
    [void](Add-Result "capability" "vulkan-1.4-advertised" "FAIL" $true `
        $null 0 "parse vkprobe apiVersion" $vkprobeResult.stdout "" `
        "vkprobe did not pass")
}
if ($icdprobe -and $resolvedIcd) {
    [void](Invoke-TestCase "capability" "icdprobe" $icdprobe @($resolvedIcd) `
        $true $TimeoutSeconds)
} else {
    [void](Add-Result "capability" "icdprobe" "SKIP" $false $null 0 `
        "icdprobe-arm64.exe vulkan_asahi.dll" "" "" "probe or ICD absent")
}
if ($resolvedVulkanInfo) {
    [void](Invoke-TestCase "capability" "vulkaninfo-summary" $resolvedVulkanInfo `
        @("--summary") ([bool]$RequireVulkanInfo) $TimeoutSeconds)
} else {
    $status = if ($RequireVulkanInfo) { "FAIL" } else { "SKIP" }
    [void](Add-Result "capability" "vulkaninfo-summary" $status `
        ([bool]$RequireVulkanInfo) $null 0 "vulkaninfo.exe --summary" "" "" `
        "vulkaninfo.exe absent")
}
if ($resolvedDeqp) {
    $qpa = Join-Path $OutDir "deqp-vk-smoke.qpa"
    [void](Invoke-TestCase "capability" "deqp-vk-smoke" $resolvedDeqp `
        @("--deqp-case=$DeqpCase", "--deqp-log-filename=$qpa", `
          "--deqp-log-images=disable", "--deqp-log-shader-sources=disable") `
        $true $LongTimeoutSeconds)
} else {
    $status = if ($RequireCts) { "FAIL" } else { "SKIP" }
    [void](Add-Result "capability" "deqp-vk-smoke" $status `
        ([bool]$RequireCts) $null 0 "deqp-vk.exe --deqp-case=$DeqpCase" `
        "" "" "Vulkan CTS binary absent; no conformance claim")
}
Invoke-BatchHealth "capability"

Write-SuiteLog "==== batch compute ===="
[void](Invoke-TestCase "compute" "empty" $vkcompute @("-v", "--mode", "empty"))
[void](Invoke-TestCase "compute" "fill-repeat8" $vkcompute `
    @("-v", "--mode", "fill", "--repeat", "8"))
[void](Invoke-TestCase "compute" "const" $vkcompute @("-v", "--mode", "const"))
[void](Invoke-TestCase "compute" "shader-verify" $vkcompute @("-v"))
Invoke-BatchHealth "compute"

Write-SuiteLog "==== batch image-offscreen ===="
[void](Invoke-TestCase "image-offscreen" "meta-clear-img2buf" $vkcube `
    @("--offscreen", "--meta-clear"))
[void](Invoke-TestCase "image-offscreen" "render-no-readback" $vkcube `
    @("--offscreen", "--no-readback"))
[void](Invoke-TestCase "image-offscreen" "render-readback" $vkcube `
    @("--offscreen"))
[void](Invoke-TestCase "image-offscreen" "render-readback-cull-none" $vkcube `
    @("--offscreen", "--cull", "none"))
Invoke-BatchHealth "image-offscreen"

if ($script:RunWindowed) {
    Write-SuiteLog "==== batch process-lifetime ===="
    for ($i = 1; $i -le $RepeatCount; $i++) {
        [void](Invoke-TestCase "process-lifetime" `
            ("cube-exit-{0:d3}" -f $i) $vkcube @("--frames", "1"))
    }
    Invoke-BatchHealth "process-lifetime"

    Write-SuiteLog "==== batch cube120 ===="
    [void](Invoke-TestCase "cube120" "surface-probe" $vkcube @("--probe-surface"))
    [void](Invoke-TestCase "cube120" "present-120" $vkcube @("--frames", "120") `
        $true $LongTimeoutSeconds)
    Invoke-BatchHealth "cube120"

    Write-SuiteLog "==== batch long-present ===="
    [void](Invoke-TestCase "long-present" "present-long" $vkcube `
        @("--frames", "$LongFrames") $true $LongTimeoutSeconds)
    Invoke-BatchHealth "long-present"
} else {
    Write-SuiteLog "SKIP all windowed batches ($($script:WindowedSkipReason))"
    [void](Add-Result "process-lifetime" "windowed-batches" "SKIP" $false `
        $null 0 "vkcube windowed tests" "" "" $script:WindowedSkipReason)
}

$finished = Get-Date
$summary = [ordered]@{
    schema = "aurora-vulkan-validation-v1"
    candidate = $Candidate
    finished = $finished.ToString("O")
    plan_only = [bool]$PlanOnly
    current_session = $script:CurrentSessionId
    active_console_session = $script:ActiveConsoleSessionId
    windowed_executed = $script:RunWindowed
    required_failures = $script:RequiredFailures
    passed = ($script:RequiredFailures -eq 0)
    result_count = $script:Results.Count
    health_snapshots = $script:HealthSnapshots
    results = $script:Results
}
$script:Results | Export-Csv -LiteralPath (Join-Path $OutDir "results.csv") `
    -NoTypeInformation -Encoding UTF8
$summary | ConvertTo-Json -Depth 8 |
    Set-Content -LiteralPath (Join-Path $OutDir "summary.json") -Encoding UTF8
Write-SuiteLog "COMPLETE required_failures=$($script:RequiredFailures) out=$OutDir"

if ($script:RequiredFailures -ne 0) { exit 1 }
exit 0
