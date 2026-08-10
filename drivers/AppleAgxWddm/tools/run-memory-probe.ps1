# SPDX-License-Identifier: MIT
param(
    [Parameter(Mandatory = $true)]
    [string]$ProbePath,

    [Parameter(Mandatory = $true)]
    [string]$OutDirectory,

    [ValidateRange(1, 30)]
    [int]$TimeoutSeconds = 10
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0

$probe = (Resolve-Path -LiteralPath $ProbePath).Path
if (-not (Test-Path -LiteralPath $probe -PathType Leaf)) {
    throw "probe does not exist: $ProbePath"
}

New-Item -ItemType Directory -Path $OutDirectory -Force | Out-Null
$out = Join-Path $OutDirectory 'agxw-memory-probe.stdout.txt'
$err = Join-Path $OutDirectory 'agxw-memory-probe.stderr.txt'
$summaryPath = Join-Path $OutDirectory 'summary.json'
Remove-Item -LiteralPath $out, $err, $summaryPath -Force -ErrorAction SilentlyContinue

$started = [DateTimeOffset]::UtcNow
$timer = [Diagnostics.Stopwatch]::StartNew()
$process = Start-Process -FilePath $probe -NoNewWindow -PassThru `
    -RedirectStandardOutput $out -RedirectStandardError $err
$timedOut = $false

while (-not $process.HasExited) {
    if ($timer.Elapsed.TotalSeconds -ge $TimeoutSeconds) {
        $timedOut = $true
        Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue
        break
    }
    Start-Sleep -Milliseconds 100
    $process.Refresh()
}

if ($timedOut) {
    # Bounded reap: never turn a killed probe into an unbounded Wait-Process.
    $reap = [Diagnostics.Stopwatch]::StartNew()
    while (-not $process.HasExited -and $reap.ElapsedMilliseconds -lt 1000) {
        Start-Sleep -Milliseconds 50
        $process.Refresh()
    }
}

$stdout = if (Test-Path -LiteralPath $out) {
    [string](Get-Content -LiteralPath $out -Raw)
} else { '' }
$stderr = if (Test-Path -LiteralPath $err) {
    # Get-Content -Raw returns $null for a real zero-byte file. Normalize it
    # so the semantic no-FAIL gate remains a Boolean true.
    [string](Get-Content -LiteralPath $err -Raw)
} else { '' }

$requiredStages = @(
    'identity',
    'create_device',
    'create_paging_queue',
    'reserve_gpu_va',
    'create_allocation',
    'make_resident',
    'map_gpu_va',
    'cpu_verify'
)
$missing = @()
foreach ($stage in $requiredStages) {
    if ($stdout -notmatch ('(?m)^PASS stage=' + [regex]::Escape($stage) + '(?: |$)')) {
        $missing += $stage
    }
}

$exitCode = if ($process.HasExited) {
    # System.Diagnostics.Process can report HasExited while its nullable
    # PowerShell ExitCode projection is still empty until the native process
    # handle is reaped. This call is nonblocking because HasExited was already
    # proven; it is not the unbounded Wait-Process cmdlet used by older
    # harnesses.
    $process.WaitForExit()
    [int]$process.ExitCode
} else { -1 }
$marker = $stdout -match '(?m)^AGXW_MEMORY_PROBE_PASS\s*$'
$passed = -not $timedOut -and $process.HasExited -and $exitCode -eq 0 -and `
    $marker -and $missing.Count -eq 0 -and `
    $stdout -notmatch '(?m)^FAIL ' -and $stderr -notmatch '(?m)^FAIL '

$summary = [ordered]@{
    schema = 'aurora.agxw.memory-probe.v1'
    started_utc = $started.ToString('o')
    finished_utc = [DateTimeOffset]::UtcNow.ToString('o')
    duration_ms = [Math]::Round($timer.Elapsed.TotalMilliseconds)
    probe_path = $probe
    probe_sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $probe).Hash.ToLowerInvariant()
    timeout_seconds = $TimeoutSeconds
    timed_out = $timedOut
    exited = $process.HasExited
    exit_code = $exitCode
    required_stages = $requiredStages
    missing_stages = $missing
    pass_marker = $marker
    passed = $passed
    stdout_path = $out
    stderr_path = $err
}
$summary | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $summaryPath -Encoding UTF8

if ($passed) {
    Write-Output 'AGXW_MEMORY_PROBE_HARNESS_PASS'
    Write-Output ("summary={0}" -f $summaryPath)
    exit 0
}

Write-Error ("AGXW memory probe failed: timeout={0} exit={1} missing={2}`n{3}`n{4}" -f `
    $timedOut, $exitCode, ($missing -join ','), $stdout, $stderr)
exit 1
