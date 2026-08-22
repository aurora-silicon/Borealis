$task = "AuroraEdgeGpuInfo"
$profile = "C:\aurora\edge687gpuinfo"
$out = "C:\aurora\edge687gpuinfo.txt"

Get-Process msedge -ErrorAction SilentlyContinue | Stop-Process -Force
Unregister-ScheduledTask -TaskName $task -Confirm:$false -ErrorAction SilentlyContinue
Remove-Item $profile -Recurse -Force -ErrorAction SilentlyContinue
Remove-Item $out -Force -ErrorAction SilentlyContinue

$edge = "C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe"
$arguments = "--disable-gpu-sandbox --use-angle=d3d11 " +
    "--remote-debugging-port=9222 --remote-allow-origins=* " +
    "--no-first-run --disable-features=msEdgeFirstRunExperience " +
    "--user-data-dir=`"$profile`" about:blank"
$action = New-ScheduledTaskAction -Execute $edge -Argument $arguments
$principal = New-ScheduledTaskPrincipal -UserId "MACBOOK-PRO\auroratest" `
    -LogonType Interactive -RunLevel Highest
Register-ScheduledTask -TaskName $task -Action $action -Principal $principal `
    -Force | Out-Null
Start-ScheduledTask -TaskName $task
Start-Sleep -Seconds 5

$target = Invoke-RestMethod -Method Put `
    "http://127.0.0.1:9222/json/new?edge://gpu"
Start-Sleep -Seconds 5
$targets = Invoke-RestMethod http://127.0.0.1:9222/json
$targets | ConvertTo-Json -Depth 4 | Set-Content -Encoding UTF8 `
    "C:\aurora\edge687gpuinfo-targets.json"
$socket = [System.Net.WebSockets.ClientWebSocket]::new()
$socket.ConnectAsync(
    [Uri]$target.webSocketDebuggerUrl,
    [Threading.CancellationToken]::None).Wait()
Start-Sleep -Seconds 5
$message = '{"id":1,"method":"Runtime.evaluate","params":{"expression":"(()=>{const w=n=>{let s='''' ;for(const c of (n.childNodes||[])){if(c.nodeType===3)s+=c.textContent;else{s+=w(c);if(c.shadowRoot)s+=w(c.shadowRoot)}}return s};return w(document)})()","returnByValue":true}}'
$bytes = [Text.Encoding]::UTF8.GetBytes($message)
$socket.SendAsync(
    [ArraySegment[byte]]::new($bytes),
    [Net.WebSockets.WebSocketMessageType]::Text,
    $true,
    [Threading.CancellationToken]::None).Wait()

$buffer = New-Object byte[] 1048576
$accumulator = New-Object IO.MemoryStream
while ($true) {
    $receive = $socket.ReceiveAsync(
        [ArraySegment[byte]]::new($buffer),
        [Threading.CancellationToken]::None).Result
    $accumulator.Write($buffer, 0, $receive.Count)
    if ($receive.EndOfMessage) {
        $text = [Text.Encoding]::UTF8.GetString($accumulator.ToArray())
        $response = $text | ConvertFrom-Json
        if ($response.id -eq 1) {
            $response.result.result.value | Set-Content -Encoding UTF8 $out
            break
        }
        $accumulator.SetLength(0)
    }
}

$socket.Dispose()
Get-Item $out | Select-Object FullName, Length
Get-Process msedge -ErrorAction SilentlyContinue | Stop-Process -Force
Unregister-ScheduledTask -TaskName $task -Confirm:$false -ErrorAction SilentlyContinue
