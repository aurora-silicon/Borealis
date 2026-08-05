[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('Debugger', 'Target')]
    [string] $Role,

    [string] $SourceRoot = 'D:\',
    [string] $InstallRoot = 'C:\ProgramData\AuroraWinDbg',
    [int] $ListenPort = 5959,
    [switch] $NoRestart
)

$ErrorActionPreference = 'Stop'

function Test-IsAdministrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Invoke-ElevatedSelf {
    $arguments = @(
        '-NoLogo', '-NoProfile', '-ExecutionPolicy', 'Bypass',
        '-File', "`"$PSCommandPath`"",
        '-Role', $Role,
        '-SourceRoot', "`"$SourceRoot`"",
        '-InstallRoot', "`"$InstallRoot`"",
        '-ListenPort', $ListenPort
    )
    if ($NoRestart) { $arguments += '-NoRestart' }
    Start-Process -FilePath 'powershell.exe' -Verb RunAs -ArgumentList $arguments | Out-Null
}

if (-not (Test-IsAdministrator)) {
    Invoke-ElevatedSelf
    exit 0
}

if ($Role -eq 'Target') {
    & bcdedit.exe /debug '{current}' on
    & bcdedit.exe /dbgsettings serial debugport:1 baudrate:115200
    if ($LASTEXITCODE -ne 0) { throw "bcdedit failed with exit code $LASTEXITCODE" }
    Write-Output 'Windows kernel debugging enabled on COM1 at 115200 baud.'
    if (-not $NoRestart) {
        shutdown.exe /r /t 0 /c 'Aurora WinDbg target: enabling kernel debugging'
    }
    exit 0
}

New-Item -ItemType Directory -Force -Path $InstallRoot | Out-Null
$agent = Join-Path $InstallRoot 'aurora-windbg-agent.ps1'
Copy-Item -Force (Join-Path $SourceRoot 'aurora-windbg-agent.ps1') $agent
Copy-Item -Recurse -Force (Join-Path $SourceRoot 'arm64') (Join-Path $InstallRoot 'arm64')

try {
    Remove-NetFirewallRule -DisplayName 'Aurora WinDbg control' -ErrorAction SilentlyContinue
} catch {
    # Older Windows images may not have the NetSecurity cmdlets installed.
}
New-NetFirewallRule -DisplayName 'Aurora WinDbg control' -Direction Inbound -Action Allow -Protocol TCP -LocalPort $ListenPort -Profile Any | Out-Null

$agentArguments = @(
    '-NoLogo', '-NoProfile', '-ExecutionPolicy', 'Bypass',
    '-File', "`"$agent`"",
    '-DebuggerExe', "`"$(Join-Path $InstallRoot 'arm64\kd.exe')`"",
    '-ListenPort', $ListenPort
)
$action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument ($agentArguments -join ' ')
$trigger = New-ScheduledTaskTrigger -AtStartup
$principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
$task = New-ScheduledTask -Action $action -Trigger $trigger -Principal $principal -Description 'Aurora WinDbg JSON control agent'
Register-ScheduledTask -TaskName 'AuroraWinDbgAgent' -InputObject $task -Force | Out-Null
Start-ScheduledTask -TaskName 'AuroraWinDbgAgent'
Write-Output "Aurora WinDbg debugger agent installed on TCP $ListenPort."
