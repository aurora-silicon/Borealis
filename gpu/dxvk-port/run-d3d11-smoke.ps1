[CmdletBinding()]
param(
    [ValidateRange(5, 300)]
    [int]$TimeoutSeconds = 45,

    [string]$EvidenceDir = $env:NTASI_DXVK_EVIDENCE_DIR
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0

$bundleRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$binDir = Join-Path $bundleRoot 'bin'
$icdManifest = Join-Path $bundleRoot 'icd\asahi_icd.json'
$icdDll = Join-Path $binDir 'vulkan_asahi.dll'

if (Test-Path (Join-Path $binDir 'd3d11probe-arm64.exe')) {
    $arch = 'arm64'
} elseif (Test-Path (Join-Path $binDir 'd3d11probe-x64.exe')) {
    $arch = 'x64'
} else {
    Write-Output 'J414S_D3D11_SMOKE_FAIL stage=preflight reason=missing-probe'
    exit 2
}

if ([string]::IsNullOrWhiteSpace($EvidenceDir)) {
    $runName = 'run-{0}-{1}' -f (Get-Date -Format 'yyyyMMdd-HHmmss'), $PID
    $EvidenceDir = Join-Path (Join-Path $env:TEMP 'j414s-dxvk-evidence') $runName
}
$EvidenceDir = [IO.Path]::GetFullPath($EvidenceDir)

function Complete-Failure {
    param(
        [Parameter(Mandatory = $true)][string]$Stage,
        [Parameter(Mandatory = $true)][string]$Reason,
        [Parameter(Mandatory = $true)][int]$Code
    )
    $marker = 'J414S_D3D11_SMOKE_FAIL stage={0} reason={1} rc={2}' -f $Stage, $Reason, $Code
    try { Set-Content -LiteralPath (Join-Path $EvidenceDir 'SUMMARY.txt') -Value $marker -Encoding ascii } catch {}
    Write-Output $marker
    exit $Code
}

$requiredFiles = @(
    (Join-Path $binDir 'd3d11.dll'),
    (Join-Path $binDir 'dxgi.dll'),
    (Join-Path $binDir 'vulkan-1.dll'),
    $icdDll,
    (Join-Path $binDir ("d3d11probe-{0}.exe" -f $arch)),
    (Join-Path $binDir ("icdprobe-{0}.exe" -f $arch)),
    (Join-Path $binDir ("vkprobe-{0}.exe" -f $arch)),
    $icdManifest
)

try {
    foreach ($path in $requiredFiles) {
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            throw "missing bundle file: $path"
        }
    }
    if (Test-Path -LiteralPath $EvidenceDir) {
        if (@(Get-ChildItem -LiteralPath $EvidenceDir -Force).Count -ne 0) {
            throw "evidence directory is not empty: $EvidenceDir"
        }
    } else {
        New-Item -ItemType Directory -Path $EvidenceDir -Force | Out-Null
    }
} catch {
    Write-Output ('J414S_D3D11_SMOKE_FAIL stage=preflight reason={0}' -f $_.Exception.Message)
    exit 2
}

$env:VK_DRIVER_FILES = $icdManifest
$env:VK_LOADER_DEBUG = 'error,warn'
$env:DXVK_LOG_LEVEL = 'info'
$env:DXVK_LOG_PATH = $EvidenceDir
$env:DXVK_HUD = ''

$context = @(
    'utc={0}' -f ([DateTime]::UtcNow.ToString('o'))
    'bundle={0}' -f $bundleRoot
    'evidence={0}' -f $EvidenceDir
    'arch={0}' -f $arch
    'pid={0}' -f $PID
    'user={0}\{1}' -f $env:USERDOMAIN, $env:USERNAME
    'session={0}' -f $env:SESSIONNAME
    'timeout_seconds={0}' -f $TimeoutSeconds
    'VK_DRIVER_FILES={0}' -f $env:VK_DRIVER_FILES
)
$context | Set-Content -LiteralPath (Join-Path $EvidenceDir '00-context.log') -Encoding ascii
try {
    & (Join-Path $env:SystemRoot 'System32\whoami.exe') /all 2>&1 |
        Add-Content -LiteralPath (Join-Path $EvidenceDir '00-context.log') -Encoding ascii
} catch {
    ('whoami_failed={0}' -f $_.Exception.Message) |
        Add-Content -LiteralPath (Join-Path $EvidenceDir '00-context.log') -Encoding ascii
}

$provenance = foreach ($path in $requiredFiles) {
    $item = Get-Item -LiteralPath $path
    $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    '{0}  {1}  {2}' -f $hash, $item.Length, $path
}
$provenance | Set-Content -LiteralPath (Join-Path $EvidenceDir '01-provenance.sha256') -Encoding ascii

function Invoke-BoundedStage {
    param(
        [Parameter(Mandatory = $true)][string]$Name,
        [Parameter(Mandatory = $true)][string]$Executable,
        [string[]]$Arguments = @(),
        [string[]]$RequiredPatterns = @()
    )

    $stdoutPath = Join-Path $EvidenceDir ("{0}.stdout.log" -f $Name)
    $stderrPath = Join-Path $EvidenceDir ("{0}.stderr.log" -f $Name)
    $combinedPath = Join-Path $EvidenceDir ("{0}.log" -f $Name)
    $start = @{
        FilePath = $Executable
        WorkingDirectory = $binDir
        PassThru = $true
        NoNewWindow = $true
        RedirectStandardOutput = $stdoutPath
        RedirectStandardError = $stderrPath
    }
    if ($Arguments.Count -ne 0) {
        $start.ArgumentList = $Arguments
    }

    Write-Output ('J414S_D3D11_SMOKE_BEGIN stage={0} arch={1}' -f $Name, $arch)
    try {
        $process = Start-Process @start
    } catch {
        Complete-Failure -Stage $Name -Reason ('start-error-{0}' -f $_.Exception.GetType().Name) -Code 2
    }

    if (-not $process.WaitForExit($TimeoutSeconds * 1000)) {
        try {
            & (Join-Path $env:SystemRoot 'System32\taskkill.exe') /PID $process.Id /T /F 2>&1 |
                Add-Content -LiteralPath $stderrPath -Encoding ascii
        } catch {}
        Complete-Failure -Stage $Name -Reason ('timeout-{0}s' -f $TimeoutSeconds) -Code 124
    }
    $process.WaitForExit()
    $process.Refresh()
    if (-not $process.HasExited) {
        Complete-Failure -Stage $Name -Reason 'exit-state-unknown' -Code 125
    }
    # On Windows PowerShell 5.1, ExitCode can remain a nullable/stale property
    # after WaitForExit unless the Process object is refreshed.  Comparing
    # $null to zero enters the failure branch and then parameter conversion
    # misleadingly prints rc=0.  Capture an explicit Int32 once and use it for
    # both the decision and evidence.
    [int]$exitCode = $process.ExitCode

    $stdout = if (Test-Path -LiteralPath $stdoutPath) {
        Get-Content -LiteralPath $stdoutPath -Raw
    } else { '' }
    $stderr = if (Test-Path -LiteralPath $stderrPath) {
        Get-Content -LiteralPath $stderrPath -Raw
    } else { '' }
    @('=== stdout ===', $stdout, '=== stderr ===', $stderr) |
        Set-Content -LiteralPath $combinedPath -Encoding ascii
    Get-Content -LiteralPath $combinedPath

    if ($exitCode -ne 0) {
        Complete-Failure -Stage $Name -Reason 'process-exit' -Code $exitCode
    }
    foreach ($pattern in $RequiredPatterns) {
        if ($stdout -notmatch $pattern) {
            Complete-Failure -Stage $Name -Reason 'semantic-marker-missing' -Code 5
        }
    }
    if ($stdout -match '(?im)^FAIL(?::|\s)') {
        Complete-Failure -Stage $Name -Reason 'semantic-fail-marker' -Code 5
    }
    Write-Output ('J414S_D3D11_SMOKE_OK stage={0}' -f $Name)
}

$quotedIcd = '"{0}"' -f $icdDll
Invoke-BoundedStage -Name '10-icd' `
    -Executable (Join-Path $binDir ("icdprobe-{0}.exe" -f $arch)) `
    -Arguments @($quotedIcd) `
    -RequiredPatterns @('(?im)^physical devices:\s*[1-9][0-9]*\s*$', '(?im)^OK\s*$')

Invoke-BoundedStage -Name '20-vulkan-loader' `
    -Executable (Join-Path $binDir ("vkprobe-{0}.exe" -f $arch)) `
    -RequiredPatterns @(
        '(?im)^loader:\s+.*\\bin\\vulkan-1\.dll\s*$',
        '(?im)^physical devices:\s*[1-9][0-9]*\s*$',
        '(?im)^OK\s*$'
    )

$escapedIcdPath = [Regex]::Escape($icdDll)
Invoke-BoundedStage -Name '30-d3d11' `
    -Executable (Join-Path $binDir ("d3d11probe-{0}.exe" -f $arch)) `
    -RequiredPatterns @(
        '(?im)^IDXGIVkInteropDevice:\s+PRESENT',
        '(?im)^\s*module\s+vulkan_asahi\.dll\s+' + $escapedIcdPath + '\s*$',
        '(?im)^\s*VERIFIED Out\[i\] == 3i for all 64 elements\s*$',
        '(?im)^\s*VERIFIED all 8 sampled texels exact\s*$',
        '(?im)^J414S_D3D11_SMOKE_PASS\s*$'
    )

$dxvkLog = Join-Path $EvidenceDir ("d3d11probe-{0}_d3d11.log" -f $arch)
if (-not (Test-Path -LiteralPath $dxvkLog -PathType Leaf) -or (Get-Item -LiteralPath $dxvkLog).Length -eq 0) {
    Complete-Failure -Stage '30-d3d11' -Reason 'dxvk-log-missing' -Code 5
}

$marker = 'J414S_D3D11_SMOKE_PASS arch={0} evidence={1}' -f $arch, $EvidenceDir
Set-Content -LiteralPath (Join-Path $EvidenceDir 'SUMMARY.txt') -Value $marker -Encoding ascii
Write-Output $marker
exit 0
