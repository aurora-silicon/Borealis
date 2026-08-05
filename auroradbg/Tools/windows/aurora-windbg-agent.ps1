<#
  Aurora headless WinDbg agent.

  This is intentionally a small Windows-side process.  kd.exe/cdb.exe are
  Microsoft's console front ends for DbgEng, so the debugging engine remains
  in the debugger VM and no WinDbg GUI is needed.  The host speaks one JSON
  line at a time on the control TCP port; KD bytes stay on the VM's COM1.
#>
[CmdletBinding()]
param(
    [int]$ListenPort = 5959,
    [string]$DebuggerExe,
    [string]$LogPath = 'C:\AuroraSilicon\windbg-agent.log',
    # TCP is the default because the ARM64 QEMU virt machine does not expose
    # a usable second Windows COM port. Pass COM2 explicitly only when a
    # machine with a real second serial port is present.
    [string]$ControlSerial = ''
)

$ErrorActionPreference = 'Stop'
$script:Debugger = $null
$script:Writer = $null
$script:Control = $null
$script:WriterLock = New-Object object
$script:Started = $false
$script:LastError = $null

function Write-AgentLog([string]$Message) {
    try {
        $parent = Split-Path -Parent $LogPath
        if ($parent) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
        Add-Content -LiteralPath $LogPath -Value ("{0:u} {1}" -f (Get-Date), $Message)
    } catch {
        # Logging must never take down the debugger control loop.
    }
}

function Send-Json($Object) {
    if (-not $script:Writer -and -not $script:Control) { return }
    $line = $Object | ConvertTo-Json -Compress -Depth 12
    [Monitor]::Enter($script:WriterLock)
    try {
        if ($script:Control) {
            $script:Control.WriteLine($line)
            $script:Control.BaseStream.Flush()
        } else {
            $script:Writer.WriteLine($line)
            $script:Writer.Flush()
        }
    } catch {
        Write-AgentLog "control write failed: $($_.Exception.Message)"
    } finally {
        [Monitor]::Exit($script:WriterLock)
    }
}

function Find-Debugger {
    if ($DebuggerExe) {
        if (-not (Test-Path -LiteralPath $DebuggerExe -PathType Leaf)) {
            throw "Debugger executable not found: $DebuggerExe"
        }
        return (Resolve-Path -LiteralPath $DebuggerExe).Path
    }
    $candidates = @(
        'C:\Program Files\Windows Kits\10\Debuggers\arm64\kd.exe',
        'C:\Program Files\Windows Kits\10\Debuggers\x64\kd.exe',
        'C:\Program Files\WinDbg\kd.exe',
        'C:\Program Files\WinDbg\amd64\kd.exe',
        (Join-Path $PSScriptRoot 'kd.exe')
    )
    foreach ($candidate in $candidates) {
        if ($candidate -and (Test-Path -LiteralPath $candidate -PathType Leaf)) {
            return (Resolve-Path -LiteralPath $candidate).Path
        }
    }
    $command = Get-Command kd.exe -ErrorAction SilentlyContinue
    if ($command) { return $command.Source }
    $command = Get-Command cdb.exe -ErrorAction SilentlyContinue
    if ($command) { return $command.Source }
    throw 'kd.exe or cdb.exe was not found. Install Microsoft WinDbg or the Windows SDK Debugging Tools.'
}

function Stop-Debugger {
    if ($script:Debugger) {
        try {
            if (-not $script:Debugger.HasExited) { $script:Debugger.Kill() }
        } catch { }
        try { $script:Debugger.Dispose() } catch { }
        $script:Debugger = $null
    }
    $script:Started = $false
}

function Start-Debugger($Params) {
    if ($script:Started -and $script:Debugger -and -not $script:Debugger.HasExited) {
        return @{ state = 'already-running'; pid = $script:Debugger.Id; exe = $script:Debugger.StartInfo.FileName }
    }
    $exe = Find-Debugger
    $port = if ($Params.port) { [string]$Params.port } else { 'COM1' }
    $baud = if ($Params.baud) { [string]$Params.baud } else { '115200' }
    # kd.exe is the DbgEng console client.  It attaches to the target's
    # emulated COM1, which QEMU connects to the physical KD stream or to the
    # target VM's COM1 socket.
    $arguments = "-k com:port=$port,baud=$baud"
    $info = New-Object System.Diagnostics.ProcessStartInfo
    $info.FileName = $exe
    $info.Arguments = $arguments
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardInput = $true
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    $process = New-Object System.Diagnostics.Process
    $process.StartInfo = $info
    $process.EnableRaisingEvents = $true
    $process.add_OutputDataReceived({
        param($Sender, $Event)
        if ($Event.Data) { Send-Json @{ event = 'output'; stream = 'stdout'; text = $Event.Data } }
    })
    $process.add_ErrorDataReceived({
        param($Sender, $Event)
        if ($Event.Data) { Send-Json @{ event = 'output'; stream = 'stderr'; text = $Event.Data } }
    })
    if (-not $process.Start()) { throw "failed to start debugger: $exe" }
    $process.BeginOutputReadLine()
    $process.BeginErrorReadLine()
    $script:Debugger = $process
    $script:Started = $true
    Write-AgentLog "started $exe $arguments (pid=$($process.Id))"

    if ($Params.symbols) {
        [void]$process.StandardInput.WriteLine(".sympath+ $($Params.symbols)")
        [void]$process.StandardInput.WriteLine('.reload')
    }
    return @{ state = 'started'; pid = $process.Id; exe = $exe; command = "$exe $arguments" }
}

function Send-DebuggerCommand([string]$Command) {
    if (-not $script:Debugger -or $script:Debugger.HasExited) {
        throw 'debugger is not running'
    }
    [void]$script:Debugger.StandardInput.WriteLine($Command)
    $script:Debugger.StandardInput.Flush()
    return @{ accepted = $true; command = $Command }
}

function Invoke-AgentRequest($Request) {
    $method = [string]$Request.method
    $params = $Request.params
    switch ($method) {
        'hello' {
            return @{ protocol = 1; name = 'aurora-windbg-agent'; state = if ($script:Started) { 'running' } else { 'idle' } }
        }
        'status' {
            $running = [bool]($script:Debugger -and -not $script:Debugger.HasExited)
            return @{ state = if ($running) { 'running' } else { 'idle' }; pid = if ($running) { $script:Debugger.Id } else { $null }; error = $script:LastError }
        }
        'start' {
            $script:LastError = $null
            return Start-Debugger $params
        }
        'exec' {
            return Send-DebuggerCommand ([string]$params.command)
        }
        'continue' {
            return Send-DebuggerCommand 'g'
        }
        'break' {
            if (-not $script:Debugger -or $script:Debugger.HasExited) { throw 'debugger is not running' }
            # A console debugger treats ETX on its input stream as a break
            # request when it is attached to a live kernel.
            [void]$script:Debugger.StandardInput.Write([char]3)
            $script:Debugger.StandardInput.Flush()
            return @{ accepted = $true; command = 'CTRL+C' }
        }
        'stop' {
            Stop-Debugger
            return @{ state = 'stopped' }
        }
        default { throw "unknown agent method: $method" }
    }
}

function Invoke-ControlLine([string]$Line) {
    $request = $null
    try {
        $request = $Line | ConvertFrom-Json
        $result = Invoke-AgentRequest $request
        Send-Json @{ id = [int]$request.id; ok = $true; result = $result }
    } catch {
        $script:LastError = $_.Exception.Message
        Write-AgentLog "request failed: $($script:LastError)"
        $id = if ($request) { [int]$request.id } else { 0 }
        Send-Json @{ id = $id; ok = $false; error = $script:LastError }
    }
}

if ($ControlSerial) {
    $control = New-Object System.IO.Ports.SerialPort
    $control.PortName = $ControlSerial
    $control.BaudRate = 115200
    $control.Parity = [System.IO.Ports.Parity]::None
    $control.DataBits = 8
    $control.StopBits = [System.IO.Ports.StopBits]::One
    $control.NewLine = "`n"
    $control.Open()
    $script:Control = $control
    Write-AgentLog "control serial $ControlSerial opened"
    try {
        while ($true) {
            $line = $control.ReadLine()
            if ($null -eq $line) { break }
            Invoke-ControlLine $line
        }
    } finally {
        Stop-Debugger
        try { $control.Dispose() } catch { }
        $script:Control = $null
    }
} else {
    $listener = New-Object System.Net.Sockets.TcpListener([System.Net.IPAddress]::Any, $ListenPort)
    $listener.Start()
    Write-AgentLog "listening on 0.0.0.0:$ListenPort"
    try {
        while ($true) {
            $client = $listener.AcceptTcpClient()
            $stream = $client.GetStream()
            # Windows PowerShell's default UTF-8 StreamWriter emits a BOM on
            # its first write.  The host JSON reader expects one JSON object
            # per line, so use UTF-8 without a preamble for the control stream.
            $utf8NoBom = [Text.UTF8Encoding]::new($false)
            $reader = New-Object System.IO.StreamReader($stream, $utf8NoBom)
            $script:Writer = New-Object System.IO.StreamWriter($stream, $utf8NoBom)
            $script:Writer.AutoFlush = $true
            try {
                while ($client.Connected) {
                    $line = $reader.ReadLine()
                    if ($null -eq $line) { break }
                    Invoke-ControlLine $line
                }
            } finally {
                try { $reader.Dispose() } catch { }
                try { $script:Writer.Dispose() } catch { }
                $script:Writer = $null
                try { $client.Dispose() } catch { }
            }
        }
    } finally {
        Stop-Debugger
        $listener.Stop()
    }
}
