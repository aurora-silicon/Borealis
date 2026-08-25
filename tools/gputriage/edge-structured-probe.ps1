[CmdletBinding(DefaultParameterSetName = "Controller")]
param(
    [Parameter(ParameterSetName = "Controller")]
    [ValidateSet("Default", "AngleD3D11", "AngleSwiftShader", "WebGpuUnsafe",
                 "WebGpuD3D11", "WebGpuCompat", "WebGpuSwiftShader")]
    [string]$Mode = "Default",

    [Parameter(ParameterSetName = "Controller")]
    [string]$OutputRoot = "C:\aurora\edge-probes",

    [Parameter(ParameterSetName = "Controller")]
    [string]$InteractiveUser,

    [Parameter(ParameterSetName = "Controller")]
    [string]$EdgePath = "C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",

    [Parameter(ParameterSetName = "Controller")]
    [ValidateRange(15, 90)]
    [int]$TimeoutSeconds = 35,

    [Parameter(Mandatory = $true, ParameterSetName = "Worker")]
    [switch]$Worker,

    [Parameter(Mandatory = $true, ParameterSetName = "Worker")]
    [string]$ConfigPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
$script:CdpRequestId = 0

function Write-JsonFile {
    param([Parameter(Mandatory = $true)][string]$Path,
          [Parameter(Mandatory = $true)]$Value)
    $json = $Value | ConvertTo-Json -Depth 100
    [IO.File]::WriteAllText($Path, $json, [Text.UTF8Encoding]::new($false))
}

function Get-FreeTcpPort {
    $listener = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, 0)
    try {
        $listener.Start()
        return ([Net.IPEndPoint]$listener.LocalEndpoint).Port
    } finally {
        $listener.Stop()
    }
}

function Open-CdpSocket {
    param([Parameter(Mandatory = $true)][string]$Uri)
    $socket = [Net.WebSockets.ClientWebSocket]::new()
    $timeout = [Threading.CancellationTokenSource]::new([TimeSpan]::FromSeconds(10))
    try {
        $socket.ConnectAsync([Uri]$Uri, $timeout.Token).GetAwaiter().GetResult()
        return $socket
    } catch {
        $socket.Dispose()
        throw
    } finally {
        $timeout.Dispose()
    }
}

function Invoke-CdpCommand {
    param([Parameter(Mandatory = $true)][Net.WebSockets.ClientWebSocket]$Socket,
          [Parameter(Mandatory = $true)][string]$Method,
          [hashtable]$Parameters = @{})

    $script:CdpRequestId += 1
    $requestId = $script:CdpRequestId
    $request = @{ id = $requestId; method = $Method; params = $Parameters }
    $payload = [Text.Encoding]::UTF8.GetBytes(($request | ConvertTo-Json -Compress -Depth 30))
    $timeout = [Threading.CancellationTokenSource]::new([TimeSpan]::FromSeconds(15))
    try {
        $segment = [ArraySegment[byte]]::new($payload)
        $Socket.SendAsync($segment, [Net.WebSockets.WebSocketMessageType]::Text,
                          $true, $timeout.Token).GetAwaiter().GetResult()
        $buffer = [byte[]]::new(16384)
        while ($true) {
            $stream = [IO.MemoryStream]::new()
            try {
                do {
                    $receive = $Socket.ReceiveAsync(
                        [ArraySegment[byte]]::new($buffer), $timeout.Token).GetAwaiter().GetResult()
                    if ($receive.MessageType -eq [Net.WebSockets.WebSocketMessageType]::Close) {
                        throw "CDP closed the WebSocket while waiting for $Method"
                    }
                    $stream.Write($buffer, 0, $receive.Count)
                } while (-not $receive.EndOfMessage)
                $responseText = [Text.Encoding]::UTF8.GetString($stream.ToArray())
            } finally {
                $stream.Dispose()
            }
            $response = $responseText | ConvertFrom-Json
            $idProperty = $response.PSObject.Properties["id"]
            if ($null -ne $idProperty -and [int]$idProperty.Value -eq $requestId) {
                $errorProperty = $response.PSObject.Properties["error"]
                if ($null -ne $errorProperty) {
                    throw "CDP $Method failed: $($errorProperty.Value | ConvertTo-Json -Compress -Depth 10)"
                }
                $resultProperty = $response.PSObject.Properties["result"]
                if ($null -eq $resultProperty) { return $null }
                return $resultProperty.Value
            }
        }
    } finally {
        $timeout.Dispose()
    }
}

function Get-EdgeRole {
    param([string]$CommandLine)
    if ([string]::IsNullOrWhiteSpace($CommandLine)) { return "unknown" }
    $match = [regex]::Match($CommandLine, '(?:^|\s)--type=(?:"([^"]+)"|([^\s]+))')
    if ($match.Success) {
        if ($match.Groups[1].Success) { return $match.Groups[1].Value }
        return $match.Groups[2].Value
    }
    return "browser"
}

function Update-EdgeProcessLifecycle {
    param([Parameter(Mandatory = $true)][string]$ProfilePath,
          [Parameter(Mandatory = $true)][hashtable]$State,
          [Parameter(Mandatory = $true)][Collections.ArrayList]$Timeline)

    $now = [DateTime]::UtcNow.ToString("o")
    $all = @(Get-CimInstance Win32_Process -Filter "Name = 'msedge.exe'" |
        Select-Object ProcessId, ParentProcessId, CommandLine, ExecutablePath, CreationDate)
    $ownedIds = [Collections.Generic.HashSet[uint32]]::new()
    foreach ($process in $all) {
        $line = [string]$process.CommandLine
        if ($line.IndexOf($ProfilePath, [StringComparison]::OrdinalIgnoreCase) -ge 0) {
            [void]$ownedIds.Add([uint32]$process.ProcessId)
        }
    }
    do {
        $added = $false
        foreach ($process in $all) {
            if ($ownedIds.Contains([uint32]$process.ParentProcessId) -and
                $ownedIds.Add([uint32]$process.ProcessId)) {
                $added = $true
            }
        }
    } while ($added)

    $active = @{}
    foreach ($process in $all) {
        $pidKey = [string][uint32]$process.ProcessId
        if (-not $ownedIds.Contains([uint32]$process.ProcessId)) { continue }
        $active[$pidKey] = $true
        if (-not $State.ContainsKey($pidKey)) {
            $record = [pscustomobject]@{
                processId = [uint32]$process.ProcessId
                parentProcessId = [uint32]$process.ParentProcessId
                role = Get-EdgeRole ([string]$process.CommandLine)
                executablePath = [string]$process.ExecutablePath
                commandLine = [string]$process.CommandLine
                creationDate = if ($null -eq $process.CreationDate) { $null } else { [string]$process.CreationDate }
                firstSeenUtc = $now
                lastSeenUtc = $now
                alive = $true
                aliveAtCollectionEnd = $null
            }
            $State[$pidKey] = $record
            [void]$Timeline.Add([pscustomobject]@{
                utc = $now
                event = "start-observed"
                processId = $record.processId
                parentProcessId = $record.parentProcessId
                role = $record.role
            })
        } else {
            $State[$pidKey].lastSeenUtc = $now
            $State[$pidKey].alive = $true
        }
    }

    foreach ($pidKey in @($State.Keys)) {
        if ($State[$pidKey].alive -and -not $active.ContainsKey($pidKey)) {
            $State[$pidKey].alive = $false
            [void]$Timeline.Add([pscustomobject]@{
                utc = $now
                event = "exit-observed"
                processId = $State[$pidKey].processId
                parentProcessId = $State[$pidKey].parentProcessId
                role = $State[$pidKey].role
            })
        }
    }
}

function Stop-OwnedEdgeTree {
    param([Parameter(Mandatory = $true)][string]$ProfilePath)
    $state = @{}
    $timeline = [Collections.ArrayList]::new()
    Update-EdgeProcessLifecycle $ProfilePath $state $timeline
    $ids = @($state.Values | Sort-Object processId -Descending | ForEach-Object { $_.processId })
    foreach ($id in $ids) {
        Stop-Process -Id $id -Force -ErrorAction SilentlyContinue
    }
}

function Add-LoopbackServerType {
    if ("AuroraLoopbackProbeServer" -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Threading;

public sealed class AuroraLoopbackProbeServer : IDisposable
{
    private readonly TcpListener listener;
    private readonly byte[] page;
    private readonly Thread thread;
    private volatile bool stopping;

    public AuroraLoopbackProbeServer(string html)
    {
        page = Encoding.UTF8.GetBytes(html);
        listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        thread = new Thread(Run);
        thread.IsBackground = true;
        thread.Name = "Aurora Edge probe loopback server";
        thread.Start();
    }

    public int Port { get { return ((IPEndPoint)listener.LocalEndpoint).Port; } }

    private void Run()
    {
        while (!stopping)
        {
            try
            {
                TcpClient client = listener.AcceptTcpClient();
                ThreadPool.QueueUserWorkItem(delegate
                {
                    try { Serve(client); }
                    catch { client.Close(); }
                });
            }
            catch (SocketException)
            {
                if (!stopping) Thread.Sleep(50);
            }
            catch (ObjectDisposedException)
            {
                if (!stopping) Thread.Sleep(50);
            }
        }
    }

    private void Serve(TcpClient client)
    {
        using (client)
        using (NetworkStream stream = client.GetStream())
        using (StreamReader reader = new StreamReader(stream, Encoding.ASCII, false, 4096, true))
        {
            string first = reader.ReadLine();
            string path = "/";
            if (!String.IsNullOrEmpty(first))
            {
                string[] fields = first.Split(' ');
                if (fields.Length > 1) path = fields[1];
            }
            string line;
            do { line = reader.ReadLine(); } while (!String.IsNullOrEmpty(line));

            bool found = path == "/" || path.StartsWith("/probe.html", StringComparison.Ordinal);
            byte[] body = found ? page : Encoding.UTF8.GetBytes("not found\n");
            string status = found ? "200 OK" : "404 Not Found";
            string headers = "HTTP/1.1 " + status + "\r\n" +
                "Content-Type: " + (found ? "text/html; charset=utf-8" : "text/plain") + "\r\n" +
                "Cache-Control: no-store\r\n" +
                "Content-Length: " + body.Length + "\r\n" +
                "Connection: close\r\n\r\n";
            byte[] headerBytes = Encoding.ASCII.GetBytes(headers);
            stream.Write(headerBytes, 0, headerBytes.Length);
            stream.Write(body, 0, body.Length);
        }
    }

    public void Dispose()
    {
        stopping = true;
        listener.Stop();
        if (thread.IsAlive) thread.Join(2000);
    }
}
'@
}

function Get-ModeArguments {
    param([Parameter(Mandatory = $true)][string]$SelectedMode)
    switch ($SelectedMode) {
        "Default" { return @() }
        "AngleD3D11" { return @("--use-angle=d3d11") }
        "AngleSwiftShader" { return @("--use-angle=swiftshader") }
        "WebGpuUnsafe" { return @("--enable-unsafe-webgpu") }
        "WebGpuD3D11" { return @("--enable-unsafe-webgpu", "--use-webgpu-adapter=d3d11") }
        "WebGpuCompat" { return @("--enable-unsafe-webgpu", "--force-webgpu-compat") }
        "WebGpuSwiftShader" { return @("--enable-unsafe-webgpu", "--use-webgpu-adapter=swiftshader") }
        default { throw "Unsupported Edge probe mode: $SelectedMode" }
    }
}

function Invoke-ProbeWorker {
    param([Parameter(Mandatory = $true)][string]$WorkerConfigPath)

    $config = Get-Content -Raw $WorkerConfigPath | ConvertFrom-Json
    $outputDirectory = [string]$config.outputDirectory
    $profilePath = [string]$config.profilePath
    $processState = @{}
    $processTimeline = [Collections.ArrayList]::new()
    $edgeRoot = $null
    $server = $null
    $browserSocket = $null
    $pageSocket = $null
    $failure = $null
    $summary = $null
    $transcriptStarted = $false
    $transcriptPath = Join-Path $outputDirectory "worker-transcript.txt"
    try {
        Start-Transcript -Path $transcriptPath -Force | Out-Null
        $transcriptStarted = $true
        Add-LoopbackServerType
        $html = [IO.File]::ReadAllText([string]$config.probeHtmlPath)
        $server = [AuroraLoopbackProbeServer]::new($html)
        $cdpPort = Get-FreeTcpPort
        $probeUrl = "http://127.0.0.1:$($server.Port)/probe.html"
        $arguments = @(
            "--user-data-dir=`"$profilePath`"",
            "--remote-debugging-port=$cdpPort",
            "--no-first-run",
            "--no-default-browser-check",
            "--disable-features=msEdgeFirstRunExperience",
            "--new-window"
        ) + @($config.modeArguments) + @($probeUrl)
        Write-JsonFile (Join-Path $outputDirectory "launch.json") ([ordered]@{
            schemaVersion = 1
            mode = [string]$config.mode
            edgePath = [string]$config.edgePath
            arguments = $arguments
            profilePath = $profilePath
            probeUrl = $probeUrl
            cdpPort = $cdpPort
            startedUtc = [DateTime]::UtcNow.ToString("o")
        })

        $startArguments = @{
            FilePath = [string]$config.edgePath
            ArgumentList = ($arguments -join " ")
            PassThru = $true
        }
        $edgeRoot = Start-Process @startArguments
        $deadline = [DateTime]::UtcNow.AddSeconds([int]$config.timeoutSeconds)
        $versionEndpoint = "http://127.0.0.1:$cdpPort/json/version"
        $browserEndpoint = $null
        while ([DateTime]::UtcNow -lt $deadline) {
            Update-EdgeProcessLifecycle $profilePath $processState $processTimeline
            try {
                $version = Invoke-RestMethod -Uri $versionEndpoint -TimeoutSec 2
                $browserEndpoint = [string]$version.webSocketDebuggerUrl
                if (-not [string]::IsNullOrWhiteSpace($browserEndpoint)) { break }
            } catch {}
            Start-Sleep -Milliseconds 250
        }
        if ([string]::IsNullOrWhiteSpace($browserEndpoint)) {
            throw "Edge did not expose CDP on its isolated debugging port"
        }

        $browserSocket = Open-CdpSocket $browserEndpoint
        $browserVersion = Invoke-CdpCommand $browserSocket "Browser.getVersion"
        Write-JsonFile (Join-Path $outputDirectory "browser-version.json") $browserVersion
        $systemInfo = Invoke-CdpCommand $browserSocket "SystemInfo.getInfo"
        Write-JsonFile (Join-Path $outputDirectory "system-info.json") $systemInfo

        $pageTarget = $null
        while ([DateTime]::UtcNow -lt $deadline) {
            Update-EdgeProcessLifecycle $profilePath $processState $processTimeline
            $targets = @(Invoke-RestMethod -Uri "http://127.0.0.1:$cdpPort/json/list" -TimeoutSec 2)
            $pageTarget = $targets | Where-Object {
                $_.type -eq "page" -and ([string]$_.url).StartsWith($probeUrl)
            } | Select-Object -First 1
            if ($null -ne $pageTarget) { break }
            Start-Sleep -Milliseconds 250
        }
        if ($null -eq $pageTarget) { throw "CDP did not report the loopback probe page" }

        $pageSocket = Open-CdpSocket ([string]$pageTarget.webSocketDebuggerUrl)
        [void](Invoke-CdpCommand $pageSocket "Runtime.enable")
        [void](Invoke-CdpCommand $pageSocket "Page.enable")
        $done = $false
        while ([DateTime]::UtcNow -lt $deadline) {
            Update-EdgeProcessLifecycle $profilePath $processState $processTimeline
            $evaluation = Invoke-CdpCommand $pageSocket "Runtime.evaluate" @{
                expression = "Boolean(globalThis.__auroraProbeDone)"
                returnByValue = $true
            }
            $done = [bool]$evaluation.result.value
            if ($done) { break }
            Start-Sleep -Milliseconds 250
        }
        if (-not $done) { throw "The page probe did not finish before the run timeout" }

        $probeEvaluation = Invoke-CdpCommand $pageSocket "Runtime.evaluate" @{
            expression = "globalThis.__auroraProbeResult"
            returnByValue = $true
            awaitPromise = $true
        }
        if ($null -ne $probeEvaluation.PSObject.Properties["exceptionDetails"]) {
            throw "CDP could not serialize the page probe result"
        }
        $pageProbe = $probeEvaluation.result.value
        Write-JsonFile (Join-Path $outputDirectory "page-probe.json") $pageProbe
        Update-EdgeProcessLifecycle $profilePath $processState $processTimeline

        $featureStatus = $null
        $gpuProperty = $systemInfo.PSObject.Properties["gpu"]
        if ($null -ne $gpuProperty) {
            $featureProperty = $gpuProperty.Value.PSObject.Properties["featureStatus"]
            if ($null -ne $featureProperty) { $featureStatus = $featureProperty.Value }
        }
        $summary = [ordered]@{
            schemaVersion = 1
            result = "complete"
            runId = [string]$config.runId
            mode = [string]$config.mode
            outputDirectory = $outputDirectory
            isSecureContext = [bool]$pageProbe.isSecureContext
            webglCreated = [bool]$pageProbe.webgl.webgl.created
            webgl2Created = [bool]$pageProbe.webgl.webgl2.created
            webgpuApiPresent = [bool]$pageProbe.webgpu.apiObjectPresent
            webgpuAdapterReturned = ($null -ne $pageProbe.webgpu.adapter -and
                -not [bool]$pageProbe.webgpu.adapter.returnedNull)
            webgpuDeviceCreated = ($null -ne $pageProbe.webgpu.device -and
                [bool]$pageProbe.webgpu.device.created)
            gpuFeatureStatus = $featureStatus
            finishedUtc = [DateTime]::UtcNow.ToString("o")
        }
    } catch {
        $failure = [ordered]@{
            schemaVersion = 1
            result = "failed"
            runId = [string]$config.runId
            mode = [string]$config.mode
            outputDirectory = $outputDirectory
            error = $_.Exception.ToString()
            failedUtc = [DateTime]::UtcNow.ToString("o")
        }
    } finally {
        if ($null -ne $pageSocket) { $pageSocket.Dispose() }
        if ($null -ne $browserSocket) { $browserSocket.Dispose() }
        if ($null -ne $edgeRoot) {
            Update-EdgeProcessLifecycle $profilePath $processState $processTimeline
            foreach ($record in $processState.Values) {
                $record.aliveAtCollectionEnd = $record.alive
            }
            [void]$processTimeline.Add([pscustomobject]@{
                utc = [DateTime]::UtcNow.ToString("o")
                event = if ($null -eq $failure) { "collection-complete" } else { "collection-failed" }
                processId = $null
                parentProcessId = $null
                role = $null
            })
            Stop-OwnedEdgeTree $profilePath
            Start-Sleep -Milliseconds 500
            Update-EdgeProcessLifecycle $profilePath $processState $processTimeline
        }
        if ($null -ne $server) { $server.Dispose() }
        Write-JsonFile (Join-Path $outputDirectory "process-lifecycle.json") ([ordered]@{
            schemaVersion = 1
            processes = @($processState.Values | Sort-Object firstSeenUtc, processId)
            gpuProcesses = @($processState.Values | Where-Object { $_.role -eq "gpu-process" } |
                Sort-Object firstSeenUtc, processId)
            timeline = @($processTimeline)
        })
        Remove-Item -LiteralPath $profilePath -Recurse -Force -ErrorAction SilentlyContinue
        if ($transcriptStarted) { Stop-Transcript | Out-Null }
    }
    if ($null -ne $failure) {
        Write-JsonFile (Join-Path $outputDirectory "failed.json") $failure
        exit 1
    }
    Write-JsonFile (Join-Path $outputDirectory "complete.json") $summary
}

function Invoke-ProbeController {
    if (-not (Test-Path -LiteralPath $EdgePath -PathType Leaf)) {
        throw "Edge executable not found: $EdgePath"
    }
    $probeHtmlPath = Join-Path $PSScriptRoot "edge-structured-probe.html"
    if (-not (Test-Path -LiteralPath $probeHtmlPath -PathType Leaf)) {
        throw "Probe page must be next to this script: $probeHtmlPath"
    }
    if ([string]::IsNullOrWhiteSpace($InteractiveUser)) {
        $InteractiveUser = [string](Get-CimInstance Win32_ComputerSystem).UserName
    }
    if ([string]::IsNullOrWhiteSpace($InteractiveUser)) {
        throw "No interactive Windows desktop user is logged on"
    }

    $runId = [DateTime]::UtcNow.ToString("yyyyMMdd-HHmmss") + "-" +
        ([Guid]::NewGuid().ToString("N").Substring(0, 8))
    $outputDirectory = Join-Path $OutputRoot $runId
    $profilePath = Join-Path $env:TEMP ("AuroraEdgeProbe-" + $runId)
    [void](New-Item -ItemType Directory -Path $outputDirectory -Force)
    $resolvedScriptPath = (Resolve-Path -LiteralPath $PSCommandPath).Path
    $resolvedHtmlPath = (Resolve-Path -LiteralPath $probeHtmlPath).Path
    $configPath = Join-Path $outputDirectory "config.json"
    Write-JsonFile $configPath ([ordered]@{
        schemaVersion = 1
        runId = $runId
        mode = $Mode
        modeArguments = @(Get-ModeArguments $Mode)
        outputDirectory = $outputDirectory
        profilePath = $profilePath
        edgePath = $EdgePath
        probeHtmlPath = $resolvedHtmlPath
        timeoutSeconds = $TimeoutSeconds
        interactiveUser = $InteractiveUser
        controllerUtc = [DateTime]::UtcNow.ToString("o")
    })

    $taskName = "AuroraEdgeProbe-$runId"
    $taskArguments = ('-NoProfile -NonInteractive -ExecutionPolicy Bypass ' +
        '-File "{0}" -Worker -ConfigPath "{1}"') -f $resolvedScriptPath, $configPath
    $action = New-ScheduledTaskAction -Execute "powershell.exe" -Argument $taskArguments
    $principal = New-ScheduledTaskPrincipal -UserId $InteractiveUser -LogonType Interactive -RunLevel Highest
    $settings = New-ScheduledTaskSettingsSet -ExecutionTimeLimit `
        ([TimeSpan]::FromSeconds($TimeoutSeconds + 30))
    try {
        $registerArguments = @{
            TaskName = $taskName
            Action = $action
            Principal = $principal
            Settings = $settings
            Force = $true
        }
        Register-ScheduledTask @registerArguments | Out-Null
        Start-ScheduledTask -TaskName $taskName
        $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds + 20)
        do {
            if ((Test-Path (Join-Path $outputDirectory "complete.json")) -or
                (Test-Path (Join-Path $outputDirectory "failed.json"))) { break }
            Start-Sleep -Milliseconds 250
        } while ([DateTime]::UtcNow -lt $deadline)
        if (-not (Test-Path (Join-Path $outputDirectory "complete.json")) -and
            -not (Test-Path (Join-Path $outputDirectory "failed.json"))) {
            Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
            throw "Edge probe task timed out; partial output is in $outputDirectory"
        }
    } finally {
        Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
    }

    Write-Output "EDGE_PROBE_OUTPUT=$outputDirectory"
    if (Test-Path (Join-Path $outputDirectory "failed.json")) {
        Get-Content -Raw (Join-Path $outputDirectory "failed.json") | Write-Output
        throw "Edge probe worker failed"
    }
    Get-Content -Raw (Join-Path $outputDirectory "complete.json") | Write-Output
}

if ($PSCmdlet.ParameterSetName -eq "Worker") {
    Invoke-ProbeWorker $ConfigPath
} else {
    Invoke-ProbeController
}
