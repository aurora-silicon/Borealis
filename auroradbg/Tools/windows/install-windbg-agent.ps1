<# Install the headless Aurora WinDbg control agent in a Windows debugger VM. #>
[CmdletBinding()]
param(
    [string]$Source = (Join-Path $PSScriptRoot 'aurora-windbg-agent.ps1'),
    [string]$InstallDir = 'C:\AuroraSilicon\windbg',
    [int]$ListenPort = 5959,
    [string]$ControlSerial = 'COM2',
    [switch]$InstallWinDbg
)

$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
Copy-Item -LiteralPath $Source -Destination (Join-Path $InstallDir 'aurora-windbg-agent.ps1') -Force

if ($InstallWinDbg) {
    $winget = Get-Command winget.exe -ErrorAction SilentlyContinue
    if (-not $winget) { throw 'winget.exe is unavailable; install WinDbg or the Windows SDK Debugging Tools manually.' }
    & $winget.Source install --id Microsoft.WinDbg --exact --accept-source-agreements --accept-package-agreements
    if ($LASTEXITCODE -ne 0) { throw "winget failed with exit code $LASTEXITCODE" }
}

$agent = Join-Path $InstallDir 'aurora-windbg-agent.ps1'
$powershell = (Get-Command powershell.exe).Source
$controlArgument = if ([string]::IsNullOrEmpty($ControlSerial)) {
    '-ControlSerial ""'
} else {
    "-ControlSerial `"$ControlSerial`""
}
$arguments = "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File `"$agent`" -ListenPort $ListenPort $controlArgument"
$action = New-ScheduledTaskAction -Execute $powershell -Argument $arguments
$trigger = New-ScheduledTaskTrigger -AtStartup
$principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
Register-ScheduledTask -TaskName 'AuroraWinDbgAgent' -Action $action -Trigger $trigger -Principal $principal -Force | Out-Null

if (Get-Command New-NetFirewallRule -ErrorAction SilentlyContinue) {
    New-NetFirewallRule -DisplayName 'Aurora WinDbg control' -Direction Inbound -Action Allow -Protocol TCP -LocalPort $ListenPort -Profile Any -ErrorAction SilentlyContinue | Out-Null
}
Start-ScheduledTask -TaskName 'AuroraWinDbgAgent'
$mode = if ([string]::IsNullOrEmpty($ControlSerial)) { "TCP $ListenPort" } else { "serial $ControlSerial" }
Write-Output "Aurora WinDbg agent installed on $mode"
