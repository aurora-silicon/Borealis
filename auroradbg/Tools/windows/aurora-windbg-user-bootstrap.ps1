[CmdletBinding()]
param(
    [string] $SourceRoot = 'D:\',
    [string] $InstallRoot = "$env:USERPROFILE\AuroraWinDbg",
    [int] $ListenPort = 5959
)

$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force -Path $InstallRoot | Out-Null
Copy-Item -Force (Join-Path $SourceRoot 'aurora-windbg-agent.ps1') (Join-Path $InstallRoot 'aurora-windbg-agent.ps1')
Copy-Item -Recurse -Force (Join-Path $SourceRoot 'arm64') (Join-Path $InstallRoot 'arm64')

$agent = Join-Path $InstallRoot 'aurora-windbg-agent.ps1'
$debugger = Join-Path $InstallRoot 'arm64\kd.exe'
$startup = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\Startup'
New-Item -ItemType Directory -Force -Path $startup | Out-Null
$launcher = Join-Path $startup 'AuroraWinDbgAgent.cmd'
$command = "powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$agent`" -DebuggerExe `"$debugger`" -ListenPort $ListenPort"
Set-Content -Encoding ASCII -Path $launcher -Value "@echo off`r`n$command`r`n"
$agentArguments = "-NoLogo -NoProfile -ExecutionPolicy Bypass -File `"$agent`" -DebuggerExe `"$debugger`" -ListenPort $ListenPort"
Start-Process -FilePath 'powershell.exe' -ArgumentList $agentArguments
Write-Output "Aurora WinDbg user agent installed on TCP $ListenPort."
